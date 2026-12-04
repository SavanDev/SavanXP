#include "webengine_script.h"

#include <quickjs.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define SCRIPT_MEMORY (8 * 1024 * 1024)
#define SCRIPT_STACK (128 * 1024)
#define SCRIPT_BUDGET_NS UINT64_C(200000000)
#define SCRIPT_DOM_BYTES (2 * 1024 * 1024)
#define SCRIPT_SOURCE_BYTES (512 * 1024)
#define SCRIPT_COUNT 128
#define SCRIPT_LISTENERS 128
#define SCRIPT_TIMERS 64
#define SCRIPT_JOBS 256
#define ARRAY_COUNT(array) (sizeof(array) / sizeof((array)[0]))

enum script_event { SCRIPT_CLICK, SCRIPT_READY, SCRIPT_LOAD };
static const char *const event_names[] = {"click", "DOMContentLoaded", "load"};

struct script_listener {
    dom_node *node;
    JSValue receiver;
    JSValue callback;
    enum script_event event;
};

struct script_timer {
    uint32_t id;
    uint64_t due;
    uint64_t interval;
    JSValue callback;
};

struct webengine_script {
    JSRuntime *runtime;
    JSContext *context;
    JSClassID node_class;
    dom_document *document;
    uint64_t (*clock_ns)(void);
    uint64_t deadline;
    size_t dom_bytes;
    size_t heap_bytes;
    uint32_t next_timer;
    size_t listeners;
    struct script_listener listener[SCRIPT_LISTENERS];
    struct script_timer timer[SCRIPT_TIMERS];
    const char *error;
    bool stopped;
    bool changed;
};

/* QuickJS counts usable bytes. A size prefix makes that accounting portable
 * and also caps the memory reserved by its allocator, including arenas. */
union script_allocation {
    size_t size;
    max_align_t alignment;
};

static size_t script_usable_size(const void *ptr)
{
    return ptr != NULL ? ((const union script_allocation *)ptr)[-1].size : 0;
}

static void *script_realloc(void *opaque, void *ptr, size_t size)
{
    struct webengine_script *script = opaque;
    union script_allocation *old = ptr != NULL ? (union script_allocation *)ptr - 1 : NULL;
    size_t base = script->heap_bytes - (old != NULL ? sizeof(*old) + old->size : 0);
    if (size == 0) {
        free(old);
        script->heap_bytes = base;
        return NULL;
    }
    if (SCRIPT_MEMORY - base < sizeof(*old) || size > SCRIPT_MEMORY - base - sizeof(*old))
        return NULL;
    union script_allocation *allocation = realloc(old, sizeof(*old) + size);
    if (allocation == NULL)
        return NULL;
    allocation->size = size;
    script->heap_bytes = base + sizeof(*allocation) + size;
    return allocation + 1;
}

static void *script_malloc(void *opaque, size_t size)
{
    return script_realloc(opaque, NULL, size);
}

static void *script_calloc(void *opaque, size_t count, size_t size)
{
    if (size == 0 || count > SIZE_MAX / size)
        return NULL;
    size_t bytes = count * size;
    void *ptr = script_malloc(opaque, bytes);
    if (ptr != NULL)
        memset(ptr, 0, bytes);
    return ptr;
}

static void script_free(void *opaque, void *ptr)
{
    script_realloc(opaque, ptr, 0);
}

static const JSMallocFunctions script_allocator = {
    script_calloc, script_malloc, script_free, script_realloc, script_usable_size
};

static int interrupt(JSContext *ctx, void *opaque)
{
    struct webengine_script *script = opaque;
    (void)ctx;
    if (!script->stopped && script->clock_ns() >= script->deadline) {
        script->stopped = true;
        script->error = "Script stopped: execution limit exceeded.";
    }
    return script->stopped;
}

static bool within_budget(struct webengine_script *script)
{
    return !interrupt(script->context, script);
}

static void begin_turn(struct webengine_script *script)
{
    JS_UpdateStackTop(script->runtime);
    script->deadline = script->clock_ns() + SCRIPT_BUDGET_NS;
}

static void consume(JSContext *ctx, JSValue result)
{
    if (JS_IsException(result)) {
        struct webengine_script *script = JS_GetContextOpaque(ctx);
        JS_FreeValue(ctx, JS_GetException(ctx));
        if (!script->stopped)
            script->error = "A page script reported an error.";
    }
    JS_FreeValue(ctx, result);
}

static void drain_jobs(struct webengine_script *script)
{
    for (unsigned i = 0; i < SCRIPT_JOBS && within_budget(script); ++i) {
        JSContext *ctx = NULL;
        int result = JS_ExecutePendingJob(script->runtime, &ctx);
        if (result < 0 && ctx != NULL)
            consume(ctx, JS_EXCEPTION);
        if (result <= 0)
            return;
    }
    if (!script->stopped && JS_IsJobPending(script->runtime)) {
        script->stopped = true;
        script->error = "Script stopped: job limit exceeded.";
    }
}

static void node_finalizer(JSRuntime *rt, JSValueConst value)
{
    (void)rt;
    dom_node_unref(JS_GetOpaque(value, JS_GetClassID(value)));
}

static JSValue wrap_node(JSContext *ctx, dom_node *node)
{
    struct webengine_script *script = JS_GetContextOpaque(ctx);
    if (node == NULL)
        return JS_NULL;
    JSValue object = JS_NewObjectClass(ctx, script->node_class);
    if (!JS_IsException(object))
        JS_SetOpaque(object, dom_node_ref(node));
    return object;
}

static dom_node *unwrap_node(JSContext *ctx, JSValueConst value)
{
    struct webengine_script *script = JS_GetContextOpaque(ctx);
    return JS_GetOpaque2(ctx, value, script->node_class);
}

static dom_string *from_js(JSContext *ctx, JSValueConst value, size_t limit)
{
    size_t length;
    const char *text = JS_ToCStringLen(ctx, &length, value);
    dom_string *string = NULL;
    if (text == NULL)
        return NULL;
    if (length > limit)
        JS_ThrowRangeError(ctx, "DOM string limit exceeded");
    else if (dom_string_create((const uint8_t *)text, length, &string) != DOM_NO_ERR)
        JS_ThrowOutOfMemory(ctx);
    JS_FreeCString(ctx, text);
    return string;
}

static JSValue to_js(JSContext *ctx, dom_string *string)
{
    if (string == NULL)
        return JS_NULL;
    JSValue value = JS_NewStringLen(ctx, dom_string_data(string), dom_string_byte_length(string));
    dom_string_unref(string);
    return value;
}

static JSValue element_by_id(JSContext *ctx, JSValueConst self, int argc, JSValueConst *argv)
{
    struct webengine_script *script = JS_GetContextOpaque(ctx);
    dom_element *element = NULL;
    (void)self;
    if (argc == 0)
        return JS_ThrowTypeError(ctx, "getElementById requires an ID");
    dom_string *id = from_js(ctx, argv[0], SCRIPT_SOURCE_BYTES);
    if (id == NULL)
        return JS_EXCEPTION;
    dom_exception error = dom_document_get_element_by_id(script->document, id, &element);
    dom_string_unref(id);
    if (error != DOM_NO_ERR)
        return JS_ThrowInternalError(ctx, "Cannot look up element");
    JSValue value = wrap_node(ctx, (dom_node *)element);
    dom_node_unref(element);
    return value;
}

static JSValue document_root(JSContext *ctx, JSValueConst self)
{
    struct webengine_script *script = JS_GetContextOpaque(ctx);
    dom_element *element = NULL;
    (void)self;
    if (dom_document_get_document_element(script->document, &element) != DOM_NO_ERR)
        return JS_ThrowInternalError(ctx, "Cannot read documentElement");
    JSValue value = wrap_node(ctx, (dom_node *)element);
    dom_node_unref(element);
    return value;
}

static JSValue document_body(JSContext *ctx, JSValueConst self)
{
    struct webengine_script *script = JS_GetContextOpaque(ctx);
    dom_html_element *element = NULL;
    (void)self;
    if (dom_html_document_get_body(script->document, &element) != DOM_NO_ERR)
        return JS_ThrowInternalError(ctx, "Cannot read body");
    JSValue value = wrap_node(ctx, (dom_node *)element);
    dom_node_unref(element);
    return value;
}

static JSValue get_text(JSContext *ctx, JSValueConst self)
{
    dom_node *node = unwrap_node(ctx, self);
    dom_string *text = NULL;
    if (node == NULL)
        return JS_EXCEPTION;
    if (dom_node_get_text_content(node, &text) != DOM_NO_ERR)
        return JS_ThrowInternalError(ctx, "Cannot read textContent");
    return to_js(ctx, text);
}

static JSValue set_text(JSContext *ctx, JSValueConst self, JSValueConst value)
{
    struct webengine_script *script = JS_GetContextOpaque(ctx);
    dom_node *node = unwrap_node(ctx, self);
    dom_string *text = NULL;
    dom_node_type type;
    if (node == NULL)
        return JS_EXCEPTION;
    if (dom_node_get_node_type(node, &type) != DOM_NO_ERR || type != DOM_ELEMENT_NODE)
        return JS_UNDEFINED;
    if (!JS_IsNull(value)) {
        text = from_js(ctx, value, SCRIPT_SOURCE_BYTES);
        if (text == NULL)
            return JS_EXCEPTION;
    }
    size_t cost = 64 + (text != NULL ? dom_string_byte_length(text) : 0);
    if (cost > SCRIPT_DOM_BYTES - script->dom_bytes) {
        dom_string_unref(text);
        return JS_ThrowRangeError(ctx, "Page DOM mutation limit exceeded");
    }
    script->dom_bytes += cost;
    dom_exception error = dom_node_set_text_content(node, text);
    dom_string_unref(text);
    script->changed = true;
    if (error != DOM_NO_ERR)
        return JS_ThrowInternalError(ctx, "Cannot write textContent");
    return JS_UNDEFINED;
}

static JSValue listen(JSContext *ctx, JSValueConst self, int argc, JSValueConst *argv, int remove)
{
    struct webengine_script *script = JS_GetContextOpaque(ctx);
    if (argc < 2 || !JS_IsFunction(ctx, argv[1]))
        return JS_UNDEFINED;
    dom_node *node = JS_GetOpaque(self, script->node_class);
    if (node == NULL) {
        JSValue global = JS_GetGlobalObject(ctx);
        bool window = JS_IsUndefined(self) || JS_IsStrictEqual(ctx, global, self);
        JS_FreeValue(ctx, global);
        if (!window)
            return JS_ThrowTypeError(ctx, "Invalid event target");
    }
    const char *name = JS_ToCString(ctx, argv[0]);
    if (name == NULL)
        return JS_EXCEPTION;
    size_t event = 0;
    while (event < ARRAY_COUNT(event_names) && strcmp(name, event_names[event]) != 0)
        ++event;
    JS_FreeCString(ctx, name);
    if (event == ARRAY_COUNT(event_names))
        return JS_UNDEFINED;
    for (size_t i = 0; i < script->listeners; ++i) {
        struct script_listener *item = &script->listener[i];
        if (item->node == node && item->event == (enum script_event)event &&
            JS_IsStrictEqual(ctx, item->callback, argv[1])) {
            if (remove) {
                JS_FreeValue(ctx, item->callback);
                JS_FreeValue(ctx, item->receiver);
                item->callback = JS_UNDEFINED;
                item->receiver = JS_UNDEFINED;
                item->node = NULL;
            }
            return JS_UNDEFINED;
        }
    }
    if (remove)
        return JS_UNDEFINED;
    if (script->listeners == SCRIPT_LISTENERS)
        return JS_ThrowRangeError(ctx, "Page event listener limit exceeded");
    script->listener[script->listeners++] = (struct script_listener){
        node, JS_DupValue(ctx, self), JS_DupValue(ctx, argv[1]), (enum script_event)event
    };
    return JS_UNDEFINED;
}

static JSValue prevent_default(JSContext *ctx, JSValueConst self, int argc, JSValueConst *argv)
{
    (void)argc;
    (void)argv;
    if (JS_SetPropertyStr(ctx, self, "defaultPrevented", JS_TRUE) < 0)
        return JS_EXCEPTION;
    return JS_UNDEFINED;
}

static void notify_target(struct webengine_script *script, enum script_event type, dom_node *node,
                          JSValue event, size_t count)
{
    JSContext *ctx = script->context;
    for (size_t i = 0; i < count && within_budget(script); ++i) {
        struct script_listener *item = &script->listener[i];
        if (item->node != node || item->event != type || JS_IsUndefined(item->callback))
            continue;
        JSValue receiver = node != NULL ? JS_DupValue(ctx, item->receiver) : JS_GetGlobalObject(ctx);
        JSValue callback = JS_DupValue(ctx, item->callback);
        if (JS_SetPropertyStr(ctx, event, "currentTarget", JS_DupValue(ctx, receiver)) >= 0)
            consume(ctx, JS_Call(ctx, callback, receiver, 1, &event));
        else
            consume(ctx, JS_EXCEPTION);
        JS_FreeValue(ctx, callback);
        JS_FreeValue(ctx, receiver);
    }
}

static bool dispatch(struct webengine_script *script, enum script_event type, dom_node *target)
{
    if (!within_budget(script) || script->listeners == 0)
        return false;
    JSContext *ctx = script->context;
    JSValue event = JS_NewObjectProto(ctx, JS_NULL);
    bool cancelled = false;
    if (JS_IsException(event) ||
        JS_SetPropertyStr(ctx, event, "type", JS_NewString(ctx, event_names[type])) < 0 ||
        JS_SetPropertyStr(ctx, event, "target", wrap_node(ctx, target)) < 0 ||
        JS_SetPropertyStr(ctx, event, "defaultPrevented", JS_FALSE) < 0 ||
        JS_SetPropertyStr(ctx, event, "preventDefault", JS_NewCFunction(ctx, prevent_default, "preventDefault", 0)) < 0) {
        consume(ctx, JS_EXCEPTION);
    } else {
        size_t count = script->listeners;
        dom_node *node = dom_node_ref(target);
        while (node != NULL && within_budget(script)) {
            dom_node *parent = NULL;
            if (type == SCRIPT_CLICK)
                (void)dom_node_get_parent_node(node, &parent);
            notify_target(script, type, node, event, count);
            dom_node_unref(node);
            node = parent;
        }
        dom_node_unref(node);
        notify_target(script, type, NULL, event, count);
        if (type == SCRIPT_CLICK && within_budget(script)) {
            JSValue value = JS_GetPropertyStr(ctx, event, "defaultPrevented");
            if (JS_IsException(value))
                consume(ctx, value);
            else {
                cancelled = JS_ToBool(ctx, value);
                JS_FreeValue(ctx, value);
            }
        }
    }
    JS_FreeValue(ctx, event);
    return cancelled;
}

static JSValue schedule(JSContext *ctx, JSValueConst self, int argc, JSValueConst *argv, int repeat)
{
    struct webengine_script *script = JS_GetContextOpaque(ctx);
    double delay = 0;
    (void)self;
    if (argc == 0 || !JS_IsFunction(ctx, argv[0]))
        return JS_ThrowTypeError(ctx, "A timer requires a function");
    if (argc > 1 && JS_ToFloat64(ctx, &delay, argv[1]) < 0)
        return JS_EXCEPTION;
    delay = !(delay >= 16) ? 16 : delay > INT32_MAX ? INT32_MAX : delay;
    if (script->next_timer == INT32_MAX)
        return JS_ThrowRangeError(ctx, "Page timer ID limit exceeded");
    for (size_t i = 0; i < SCRIPT_TIMERS; ++i) {
        struct script_timer *timer = &script->timer[i];
        if (timer->id != 0)
            continue;
        uint64_t ns = (uint64_t)delay * 1000000;
        *timer = (struct script_timer){
            ++script->next_timer, script->clock_ns() + ns, repeat ? ns : 0, JS_DupValue(ctx, argv[0])
        };
        return JS_NewUint32(ctx, timer->id);
    }
    return JS_ThrowRangeError(ctx, "Page timer limit exceeded");
}

static JSValue clear_timer(JSContext *ctx, JSValueConst self, int argc, JSValueConst *argv)
{
    struct webengine_script *script = JS_GetContextOpaque(ctx);
    uint32_t id;
    (void)self;
    if (argc == 0)
        return JS_UNDEFINED;
    if (JS_ToUint32(ctx, &id, argv[0]) < 0)
        return JS_EXCEPTION;
    for (size_t i = 0; id != 0 && i < SCRIPT_TIMERS; ++i) {
        struct script_timer *timer = &script->timer[i];
        if (timer->id == id) {
            JS_FreeValue(ctx, timer->callback);
            timer->id = 0;
            break;
        }
    }
    return JS_UNDEFINED;
}

#define LISTENER_METHODS \
    JS_CFUNC_MAGIC_DEF("addEventListener", 2, listen, 0), \
    JS_CFUNC_MAGIC_DEF("removeEventListener", 2, listen, 1)

static const JSCFunctionListEntry node_methods[] = {
    JS_CGETSET_DEF("textContent", get_text, set_text),
    LISTENER_METHODS,
};
static const JSCFunctionListEntry document_methods[] = {
    JS_CFUNC_DEF("getElementById", 1, element_by_id),
    JS_CGETSET_DEF("documentElement", document_root, NULL),
    JS_CGETSET_DEF("body", document_body, NULL),
};
static const JSCFunctionListEntry window_methods[] = {
    JS_CFUNC_MAGIC_DEF("setTimeout", 2, schedule, 0),
    JS_CFUNC_MAGIC_DEF("setInterval", 2, schedule, 1),
    JS_CFUNC_DEF("clearTimeout", 1, clear_timer),
    JS_CFUNC_DEF("clearInterval", 1, clear_timer),
    LISTENER_METHODS,
};

struct webengine_script *webengine_script_open(dom_document *document, uint64_t (*clock_ns)(void))
{
    struct webengine_script *script = calloc(1, sizeof(*script));
    if (script == NULL)
        return NULL;
    script->document = document;
    script->clock_ns = clock_ns;
    script->runtime = JS_NewRuntime2(&script_allocator, script);
    if (script->runtime == NULL)
        goto failed;
    JS_SetMemoryLimit(script->runtime, SCRIPT_MEMORY);
    JS_SetMaxStackSize(script->runtime, SCRIPT_STACK);
    script->context = JS_NewContext(script->runtime);
    if (script->context == NULL)
        goto failed;
    JSContext *ctx = script->context;
    JS_SetContextOpaque(ctx, script);
    JS_SetInterruptHandler(script->runtime, interrupt, script);
    begin_turn(script);
    JS_NewClassID(script->runtime, &script->node_class);
    const JSClassDef node_class = {.class_name = "DOMNode", .finalizer = node_finalizer};
    if (JS_NewClass(script->runtime, script->node_class, &node_class) < 0)
        goto failed;
    JSValue prototype = JS_NewObject(ctx);
    if (JS_IsException(prototype))
        goto failed;
    int result = JS_SetPropertyFunctionList(ctx, prototype, node_methods, ARRAY_COUNT(node_methods));
    JS_SetClassProto(ctx, script->node_class, prototype);
    if (result < 0)
        goto failed;
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue doc = wrap_node(ctx, (dom_node *)document);
    result = JS_IsException(doc) ? -1 :
        JS_SetPropertyFunctionList(ctx, doc, document_methods, ARRAY_COUNT(document_methods));
    if (result >= 0)
        result = JS_SetPropertyStr(ctx, global, "document", JS_DupValue(ctx, doc));
    if (result >= 0)
        result = JS_SetPropertyStr(ctx, global, "window", JS_DupValue(ctx, global));
    if (result >= 0)
        result = JS_SetPropertyFunctionList(ctx, global, window_methods, ARRAY_COUNT(window_methods));
    JS_FreeValue(ctx, doc);
    JS_FreeValue(ctx, global);
    if (result >= 0)
        return script;
failed:
    webengine_script_close(script);
    return NULL;
}

void webengine_script_close(struct webengine_script *script)
{
    if (script == NULL)
        return;
    if (script->context != NULL) {
        for (size_t i = 0; i < script->listeners; ++i) {
            JS_FreeValue(script->context, script->listener[i].callback);
            JS_FreeValue(script->context, script->listener[i].receiver);
        }
        for (size_t i = 0; i < SCRIPT_TIMERS; ++i) {
            if (script->timer[i].id != 0)
                JS_FreeValue(script->context, script->timer[i].callback);
        }
        JS_FreeContext(script->context);
    }
    if (script->runtime != NULL)
        JS_FreeRuntime(script->runtime);
    free(script);
}

static dom_string *inline_source(dom_node *node)
{
    dom_string *src_name = NULL, *type_name = NULL, *src = NULL, *type = NULL, *source = NULL;
    if (dom_string_create_interned((const uint8_t *)"src", 3, &src_name) == DOM_NO_ERR &&
        dom_string_create_interned((const uint8_t *)"type", 4, &type_name) == DOM_NO_ERR &&
        dom_element_get_attribute(node, src_name, &src) == DOM_NO_ERR && src == NULL &&
        dom_element_get_attribute(node, type_name, &type) == DOM_NO_ERR &&
        (type == NULL || dom_string_byte_length(type) == 0 ||
         strcasecmp(dom_string_data(type), "text/javascript") == 0 ||
         strcasecmp(dom_string_data(type), "application/javascript") == 0)) {
        (void)dom_node_get_text_content(node, &source);
    }
    dom_string_unref(type);
    dom_string_unref(src);
    dom_string_unref(type_name);
    dom_string_unref(src_name);
    return source;
}

void webengine_script_load(struct webengine_script *script)
{
    dom_string *tag = NULL;
    dom_nodelist *nodes = NULL;
    dom_string *sources[SCRIPT_COUNT] = {0};
    uint32_t count = 0;
    size_t bytes = 0;
    if (dom_string_create_interned((const uint8_t *)"script", 6, &tag) == DOM_NO_ERR &&
        dom_document_get_elements_by_tag_name(script->document, tag, &nodes) == DOM_NO_ERR) {
        (void)dom_nodelist_get_length(nodes, &count);
    }
    dom_string_unref(tag);
    begin_turn(script);
    if (count > SCRIPT_COUNT) {
        script->error = "Page script count limit exceeded.";
        count = SCRIPT_COUNT;
    }
    /* Snapshot inline source before a script can change the tree. */
    for (uint32_t i = 0; i < count && within_budget(script); ++i) {
        dom_node *node = NULL;
        if (dom_nodelist_item(nodes, i, &node) == DOM_NO_ERR && node != NULL)
            sources[i] = inline_source(node);
        dom_node_unref(node);
        if (sources[i] != NULL) {
            bytes += dom_string_byte_length(sources[i]);
            if (bytes > SCRIPT_SOURCE_BYTES) {
                dom_string_unref(sources[i]);
                sources[i] = NULL;
                script->error = "Page script source limit exceeded.";
                break;
            }
        }
    }
    if (nodes != NULL)
        dom_nodelist_unref(nodes);
    for (uint32_t i = 0; i < count; ++i) {
        dom_string *source = sources[i];
        if (source != NULL && within_budget(script)) {
            consume(script->context, JS_Eval(script->context, dom_string_data(source),
                dom_string_byte_length(source), "inline script", JS_EVAL_TYPE_GLOBAL));
            drain_jobs(script);
        }
        dom_string_unref(source);
    }
    dispatch(script, SCRIPT_READY, (dom_node *)script->document);
    drain_jobs(script);
    dispatch(script, SCRIPT_LOAD, (dom_node *)script->document);
    drain_jobs(script);
}

bool webengine_script_click(struct webengine_script *script, dom_node *element)
{
    if (script == NULL || script->stopped || element == NULL)
        return false;
    begin_turn(script);
    bool cancelled = dispatch(script, SCRIPT_CLICK, element);
    drain_jobs(script);
    return cancelled;
}

void webengine_script_tick(struct webengine_script *script)
{
    if (script == NULL || script->stopped)
        return;
    begin_turn(script);
    uint64_t now = script->clock_ns();
    uint32_t last_id = script->next_timer;
    for (size_t i = 0; i < SCRIPT_TIMERS && within_budget(script); ++i) {
        struct script_timer *timer = &script->timer[i];
        if (timer->id == 0 || timer->id > last_id || timer->due > now)
            continue;
        JSValue callback = timer->callback;
        if (timer->interval == 0)
            timer->id = 0;
        else {
            JS_DupValue(script->context, callback);
            timer->due = now + timer->interval;
        }
        consume(script->context, JS_Call(script->context, callback, JS_UNDEFINED, 0, NULL));
        JS_FreeValue(script->context, callback);
        drain_jobs(script);
    }
}

bool webengine_script_has_timers(const struct webengine_script *script)
{
    if (script == NULL || script->stopped)
        return false;
    for (size_t i = 0; i < SCRIPT_TIMERS; ++i) {
        if (script->timer[i].id != 0)
            return true;
    }
    return false;
}

bool webengine_script_changed(struct webengine_script *script)
{
    if (script == NULL)
        return false;
    bool changed = script->changed;
    script->changed = false;
    return changed;
}

const char *webengine_script_error(const struct webengine_script *script)
{
    return script != NULL ? script->error : NULL;
}
