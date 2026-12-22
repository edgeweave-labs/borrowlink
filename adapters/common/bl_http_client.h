#pragma once

/*
 * HTTP profile, initiator side, on top of bl_driver (PROTOCOL.md section 9).
 *
 * The device sends one request (bl_http_client_send) and receives one response
 * (bl_http_client_feed, called from bl_driver_ops.on_data).  Neither side is
 * ever assembled in memory: the request goes out as the head and the body
 * slices the caller hands over, the response comes back as a head event and
 * body slices, and DATA_END_STREAM is the only end marker.  The caller's
 * limits (bl_http_limits) are checked by bl_http_rx before the field they
 * guard is collected; an overrun ends the session with RESET: LIMIT_EXCEEDED.
 *
 * Wiring (the whole of an adapter's part):
 *
 *     bl_driver_ops ops = { .send = ..., .on_data = my_on_data, .on_end = ... };
 *     // HELLO profile = BORROWLINK_PROFILE_HTTP; after on_open:
 *     bl_http_client_send(drv, BL_HTTP_GET, url, url_len, hdr, hdr_len,
 *                         NULL, 0, &lim, scratch, sizeof(scratch));
 *     // my_on_data(): return bl_http_client_feed(drv, &rx, data, size,
 *     //                                         end_stream, my_on_event, ctx);
 *
 * The response is complete when the parser reported BL_HTTP_EV_END (rx->ended) and
 * did not fail (rx->failed == 0), whatever on_end says: a response that is
 * refused in its final frame has already closed both directions, so the session
 * ends normally and there is nothing left to RESET.
 *
 * A failed session ends in on_end: BL_ACT_SESSION_RESET carries the peer's
 * reason (BORROWLINK_RESET_NO_NETWORK, UPSTREAM_FAILED, UPSTREAM_TIMEOUT,
 * REJECTED, LIMIT_EXCEEDED, ...) in reset_reason, which the product maps to its
 * own error.  The core never retries.
 */

#include <bl_driver.h>
#include <borrowlink/http.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*bl_http_event_fn)(void *ctx, const bl_http_event *event);

/* Encodes the request head into `scratch` (at least 5 + url_len + headers_len
 * bytes) and sends head, then body (if any) through the session.  The
 * request's direction is closed (DATA_END_MESSAGE_STREAM) after the last byte,
 * so the Host knows the request is complete.  `lim` applies to the request, its
 * body included (max_body 0 allows none); it need not be the one given to the
 * receive parser.  Errors: those of bl_http_encode_request(),
 * BL_ERROR_LIMIT_EXCEEDED for the body (nothing is sent in either case), then
 * those of bl_driver_send(): BL_ERROR_STATE also when ops.send replaced the link
 * while the head went out, and the body then stays out of the new session. */
bl_result bl_http_client_send(bl_driver *driver, uint8_t method,
                              const char *url, size_t url_len,
                              const char *headers, size_t headers_len,
                              const uint8_t *body, size_t body_len,
                              const bl_http_limits *lim, uint8_t *scratch,
                              size_t scratch_cap);

/* Runs the receive parser over one DATA payload (the on_data hook) and calls
 * `fn` for each HEAD, BODY and END event.  Returns 0, or the RESET reason the
 * hook must return: LIMIT_EXCEEDED for a limit, PROTOCOL_ERROR for anything
 * malformed.  After a failure `rx` is dead until bl_http_rx_init().
 *
 * `driver` is the one whose hook this is.  `fn` may report its link lost or
 * closed, make `rx` ready for the next response and start on a new link: the rest
 * of the payload is then dropped, without another event. */
uint8_t bl_http_client_feed(const bl_driver *driver, bl_http_rx *rx,
                            const uint8_t *data, size_t size, int end_stream,
                            bl_http_event_fn fn, void *ctx);

#ifdef __cplusplus
}
#endif
