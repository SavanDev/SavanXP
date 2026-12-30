#include "content_pipe.h"

#include "sxn/sxn.h"

#include <stdlib.h>
#include <string.h>

void webview_pipe_rx_init(struct webview_pipe_rx *rx)
{
    memset(rx, 0, sizeof(*rx));
}

void webview_pipe_rx_reset(struct webview_pipe_rx *rx)
{
    free(rx->payload);
    memset(rx, 0, sizeof(*rx));
}

int webview_pipe_rx_step(struct webview_pipe_rx *rx, long fd,
                         struct webview_ipc_header *out_header, uint8_t **out_payload)
{
    for (;;)
    {
        if (rx->header_got < sizeof(rx->header))
        {
            unsigned char *dst = (unsigned char *)&rx->header + rx->header_got;
            unsigned long want = (unsigned long)(sizeof(rx->header) - rx->header_got);
            long got = sxn_read(fd, dst, want);

            if (got == -SAVANXP_EAGAIN)
            {
                return 0;
            }
            if (got <= 0)
            {
                return -1;
            }
            rx->header_got += (size_t)got;
            if (rx->header_got < sizeof(rx->header))
            {
                continue;
            }
            if (!webview_ipc_header_valid(&rx->header))
            {
                return -1;
            }
            if (rx->header.payload_size == 0)
            {
                *out_header = rx->header;
                *out_payload = NULL;
                rx->header_got = 0;
                rx->payload_got = 0;
                return 1;
            }
            rx->payload = malloc(rx->header.payload_size);
            if (rx->payload == NULL)
            {
                return -1;
            }
            rx->payload_got = 0;
        }
        else
        {
            unsigned long want = (unsigned long)(rx->header.payload_size - rx->payload_got);
            if (want > 4096u)
            {
                want = 4096u;
            }
            long got = sxn_read(fd, rx->payload + rx->payload_got, want);

            if (got == -SAVANXP_EAGAIN)
            {
                return 0;
            }
            if (got <= 0)
            {
                return -1;
            }
            rx->payload_got += (size_t)got;
            if (rx->payload_got == rx->header.payload_size)
            {
                *out_header = rx->header;
                *out_payload = rx->payload;
                rx->payload = NULL;
                rx->header_got = 0;
                rx->payload_got = 0;
                return 1;
            }
        }
    }
}

void webview_pipe_tx_init(struct webview_pipe_tx *tx)
{
    tx->head = NULL;
    tx->tail = NULL;
}

void webview_pipe_tx_clear(struct webview_pipe_tx *tx)
{
    while (tx->head != NULL)
    {
        struct webview_tx_node *node = tx->head;
        tx->head = node->next;
        free(node->payload);
        free(node);
    }
    tx->tail = NULL;
}

bool webview_pipe_tx_pending(const struct webview_pipe_tx *tx)
{
    return tx->head != NULL;
}

int webview_pipe_tx_enqueue(struct webview_pipe_tx *tx, const struct webview_ipc_header *header,
                            uint8_t *payload)
{
    struct webview_tx_node *node = calloc(1, sizeof(*node));

    if (node == NULL)
    {
        free(payload);
        return -1;
    }
    node->header = *header;
    node->payload = payload;
    if (tx->tail != NULL)
    {
        tx->tail->next = node;
    }
    else
    {
        tx->head = node;
    }
    tx->tail = node;
    return 0;
}

/* SavanXP non-blocking pipe writes up to kPipeCapacity (8192) succeed whole or
 * return -EAGAIN. Step down chunk size on -EAGAIN so partial free space in the
 * pipe is always used without spinning against SXN_IO_WRITE readiness. */
static long pipe_write_adaptive(long fd, const void *data, size_t remaining)
{
    static const size_t k_steps[] = { 4096u, 256u, 16u, 1u };

    for (size_t i = 0; i < sizeof(k_steps) / sizeof(k_steps[0]); ++i)
    {
        size_t chunk = remaining < k_steps[i] ? remaining : k_steps[i];
        long wrote = sxn_write(fd, data, (unsigned long)chunk);

        if (wrote != -SAVANXP_EAGAIN)
        {
            return wrote;
        }
        if (chunk == 1u)
        {
            return -SAVANXP_EAGAIN;
        }
    }
    return -SAVANXP_EAGAIN;
}

int webview_pipe_tx_step(struct webview_pipe_tx *tx, long fd)
{
    while (tx->head != NULL)
    {
        struct webview_tx_node *node = tx->head;
        size_t total = sizeof(node->header) + (size_t)node->header.payload_size;
        const unsigned char *src;
        size_t remaining;
        long wrote;

        if (node->sent < sizeof(node->header))
        {
            src = (const unsigned char *)&node->header + node->sent;
            remaining = sizeof(node->header) - node->sent;
        }
        else
        {
            size_t off = node->sent - sizeof(node->header);
            src = node->payload + off;
            remaining = (size_t)node->header.payload_size - off;
        }
        wrote = pipe_write_adaptive(fd, src, remaining);
        if (wrote == -SAVANXP_EAGAIN)
        {
            return 0;
        }
        if (wrote <= 0)
        {
            return -1;
        }
        node->sent += (size_t)wrote;
        if (node->sent == total)
        {
            tx->head = node->next;
            if (tx->head == NULL)
            {
                tx->tail = NULL;
            }
            free(node->payload);
            free(node);
        }
    }
    return 0;
}
