#include "bl_http_client.h"

bl_result bl_http_client_send(bl_driver *driver, uint8_t method,
                              const char *url, size_t url_len,
                              const char *headers, size_t headers_len,
                              const uint8_t *body, size_t body_len,
                              const bl_http_limits *lim, uint8_t *scratch,
                              size_t scratch_cap)
{
    size_t head_len = 0u;
    size_t body_total = 0u;
    uint32_t link;
    bl_result result;

    if (driver == NULL || (body == NULL && body_len != 0u)) {
        return BL_ERROR_ARGUMENT;
    }
    result = bl_http_encode_request(scratch, scratch_cap, &head_len, method,
                                    url, url_len, headers, headers_len, lim);
    if (result != BL_OK) {
        return result;
    }
    result = bl_http_body_add(&body_total, body_len, lim);
    if (result != BL_OK) {
        return result;
    }
    if (body_len == 0u) {
        return bl_driver_send(driver, scratch, head_len, 1, 1);
    }
    link = driver->link;
    result = bl_driver_send(driver, scratch, head_len, 0, 0);
    if (result != BL_OK) {
        return result;
    }
    if (driver->link != link) {
        return BL_ERROR_STATE; /* the head went with the old link */
    }
    return bl_driver_send(driver, body, body_len, 1, 1);
}

uint8_t bl_http_client_feed(const bl_driver *driver, bl_http_rx *rx,
                            const uint8_t *data, size_t size, int end_stream,
                            bl_http_event_fn fn, void *ctx)
{
    const uint32_t link = driver->link;
    size_t off = 0u;

    for (;;) {
        bl_http_event ev;
        size_t used = 0u;
        bl_result r = bl_http_rx_feed(rx, data == NULL ? NULL : data + off, size - off, end_stream,
                                      &used, &ev);

        if (r != BL_OK) {
            return r == BL_ERROR_LIMIT_EXCEEDED
                       ? BORROWLINK_RESET_LIMIT_EXCEEDED
                       : BORROWLINK_RESET_PROTOCOL_ERROR;
        }
        off += used;
        if (ev.kind == BL_HTTP_EV_NONE) {
            return 0u;
        }
        if (fn != NULL) {
            fn(ctx, &ev);
            if (driver->link != link) {
                return 0u; /* the exchange is over, and `rx` may be the next one's */
            }
        }
        if (ev.kind == BL_HTTP_EV_END) {
            return 0u;
        }
    }
}
