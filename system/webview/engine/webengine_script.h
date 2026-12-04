#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <dom/dom.h>

struct webengine_script;

/* A page owns its realm. The clock is monotonic in nanoseconds. Destroy the
 * realm before releasing the page's document. All calls use the UI thread. */
struct webengine_script *webengine_script_open(dom_document *document, uint64_t (*clock_ns)(void));
void webengine_script_close(struct webengine_script *script);
void webengine_script_load(struct webengine_script *script);
bool webengine_script_click(struct webengine_script *script, dom_node *element);
void webengine_script_tick(struct webengine_script *script);
bool webengine_script_has_timers(const struct webengine_script *script);
bool webengine_script_changed(struct webengine_script *script);
const char *webengine_script_error(const struct webengine_script *script);
