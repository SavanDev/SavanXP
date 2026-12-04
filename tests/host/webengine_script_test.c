#define _POSIX_C_SOURCE 200809L

#include "webengine_html.h"
#include "webengine_script.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static uint64_t clock_ns(void)
{
    struct timespec now;
    assert(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    return (uint64_t)now.tv_sec * 1000000000 + (uint64_t)now.tv_nsec;
}

static dom_document *page(const char *corpus, const char *name, bool scripting)
{
    char path[1024];
    char html[4096];
    int n = snprintf(path, sizeof(path), "%s/%s", corpus, name);
    assert(n > 0 && (size_t)n < sizeof(path));
    FILE *file = fopen(path, "rb");
    assert(file != NULL);
    size_t size = fread(html, 1, sizeof(html), file);
    assert(size != 0 && feof(file) && !ferror(file));
    fclose(file);
    dom_document *document = webengine_parse_html_mode((const uint8_t *)html, size, NULL, NULL, 0, scripting);
    assert(document != NULL);
    return document;
}

static dom_element *by_id(dom_document *document, const char *id)
{
    dom_string *name = NULL;
    dom_element *element = NULL;
    assert(dom_string_create((const uint8_t *)id, strlen(id), &name) == DOM_NO_ERR);
    assert(dom_document_get_element_by_id(document, name, &element) == DOM_NO_ERR);
    dom_string_unref(name);
    return element;
}

static void expect_text(dom_document *document, const char *id, const char *expected)
{
    dom_element *element = by_id(document, id);
    dom_string *text = NULL;
    assert(element != NULL);
    assert(dom_node_get_text_content(element, &text) == DOM_NO_ERR && text != NULL);
    assert(dom_string_byte_length(text) == strlen(expected));
    assert(memcmp(dom_string_data(text), expected, strlen(expected)) == 0);
    dom_string_unref(text);
    dom_node_unref(element);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    dom_document *document = page(argv[1], "e7-script.html", false);
    expect_text(document, "ready", "Before scripting");
    expect_text(document, "fallback", "Scripting disabled");
    dom_node_unref(document);

    document = page(argv[1], "e7-script.html", true);
    assert(by_id(document, "fallback") == NULL);
    struct webengine_script *script = webengine_script_open(document, clock_ns);
    assert(script != NULL);
    webengine_script_load(script);
    assert(webengine_script_changed(script));
    assert(!webengine_script_changed(script));
    expect_text(document, "ready", "Script loaded");
    assert(webengine_script_has_timers(script));
    assert(nanosleep(&(struct timespec){.tv_nsec = 50000000}, NULL) == 0);
    webengine_script_tick(script);
    expect_text(document, "timer", "Timer fired");
    assert(!webengine_script_has_timers(script));
    dom_element *control = by_id(document, "control");
    assert(control != NULL);
    assert(webengine_script_click(script, (dom_node *)control));
    dom_node_unref(control);
    expect_text(document, "clicked", "Click handled");
    assert(webengine_script_error(script) == NULL);
    webengine_script_close(script);
    dom_node_unref(document);

    document = page(argv[1], "e7-memory.html", true);
    script = webengine_script_open(document, clock_ns);
    assert(script != NULL);
    webengine_script_load(script);
    expect_text(document, "memory", "Two buffers allocated");
    assert(webengine_script_error(script) != NULL);
    webengine_script_close(script);
    dom_node_unref(document);

    document = page(argv[1], "e7-loop.html", true);
    script = webengine_script_open(document, clock_ns);
    assert(script != NULL);
    webengine_script_load(script);
    assert(webengine_script_error(script) != NULL);
    assert(strstr(webengine_script_error(script), "execution limit") != NULL);
    assert(!webengine_script_has_timers(script));
    webengine_script_tick(script);
    expect_text(document, "loop", "Document still visible");
    webengine_script_close(script);
    dom_node_unref(document);
    puts("WEB ENGINE SCRIPT PASS");
    return 0;
}
