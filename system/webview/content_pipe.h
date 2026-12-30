#pragma once

/* Non-blocking framed pipe transport shared by /system/webview.sxe and
 * /system/webview_content.sxe (E8). Both endpoints multiplex read and write
 * readiness through sxn_wait_io so large HTML pages and display lists can
 * never deadlock on kernel pipe buffers. */

#include "content_ipc.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct webview_pipe_rx {
    struct webview_ipc_header header;
    size_t header_got;
    uint8_t *payload;
    size_t payload_got;
};

struct webview_tx_node {
    struct webview_ipc_header header;
    uint8_t *payload;
    size_t sent; /* 0..sizeof(header) + header.payload_size */
    struct webview_tx_node *next;
};

struct webview_pipe_tx {
    struct webview_tx_node *head;
    struct webview_tx_node *tail;
};

void webview_pipe_rx_init(struct webview_pipe_rx *rx);
void webview_pipe_rx_reset(struct webview_pipe_rx *rx);

/* Reads from non-blocking `fd`.
 * Returns:
 *   1: complete message ready in `*out_header` and `*out_payload` (caller frees)
 *   0: would block (-EAGAIN), wait for SXN_IO_READ
 *  -1: EOF, error, OOM, or malformed header */
int webview_pipe_rx_step(struct webview_pipe_rx *rx, long fd,
                         struct webview_ipc_header *out_header, uint8_t **out_payload);

void webview_pipe_tx_init(struct webview_pipe_tx *tx);
void webview_pipe_tx_clear(struct webview_pipe_tx *tx);
bool webview_pipe_tx_pending(const struct webview_pipe_tx *tx);

/* Takes ownership of `payload` (malloc'd, or NULL when header->payload_size == 0)
 * on success (0). On failure (-1), frees `payload`. */
int webview_pipe_tx_enqueue(struct webview_pipe_tx *tx, const struct webview_ipc_header *header,
                            uint8_t *payload);

/* Writes queued bytes to non-blocking `fd`.
 * Returns:
 *   0: drained or would block (-EAGAIN)
 *  -1: fatal write error (-EPIPE, etc.) */
int webview_pipe_tx_step(struct webview_pipe_tx *tx, long fd);
