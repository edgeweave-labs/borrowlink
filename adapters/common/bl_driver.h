#pragma once

/*
 * Platform-neutral adapter glue.
 *
 * Joins the stream binding, the session reducer and the Message profile
 * parser, and executes the reducer's actions.  It performs no I/O of its own:
 * bytes leave through ops->send and arrive through bl_driver_feed(), time
 * comes in as arguments.  A Linux socket adapter, an ESP-IDF Wi-Fi adapter and
 * the in-memory fake adapter in tests/ all plug into the same driver.
 *
 * Not part of the core: it lives under adapters/ and may be replaced by a
 * platform's own event loop.  RELIABLE, stream binding.  Profile: Message by
 * default; any other profile (HTTP: adapters/common/bl_http_client.h) sets
 * ops.on_data and receives the DATA payloads itself.
 */

#include <borrowlink/binding.h>
#include <borrowlink/message.h>
#include <borrowlink/session.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    /* Transmit `n` bytes of the stream.  Return 0 on success. */
    int (*send)(void *ctx, const uint8_t *bytes, size_t n);
    /* Optional (may be NULL). */
    void (*on_open)(void *ctx, const bl_action *open);
    void (*on_msg)(void *ctx, const bl_msg_event *event);
    /* Optional.  A profile other than Message: when set, the DATA payloads of
     * the session go here (in arrival order, any fragmentation) and the Message
     * parser is not used.  `end_message` and `end_stream` are the opcode's
     * flags; a profile that cares about neither (HTTP) ignores end_message.
     * Return 0, or a BORROWLINK_RESET_* reason: the driver then ends the
     * session with that RESET once the current action is done. */
    uint8_t (*on_data)(void *ctx, const uint8_t *data, size_t size,
                       int end_message, int end_stream);
    void (*on_status)(void *ctx, const uint8_t *data, size_t size);
    /* SESSION_RESET, SET_LINK_IDLE or DISCONNECT, once per session.  The driver
     * is idle when this hook has returned; inside it bl_driver_start() is still
     * BL_ERROR_BUSY (unless the hook first reports the link lost).  It also fires, without an on_open, for a HELLO of the Host
     * on an idle link, which the driver refuses (SESSION_RESET, local,
     * REJECTED).  If the Host's last frame carries a broken Message, both
     * directions are closed and no RESET can be sent: the hook then reports
     * SESSION_RESET, local, PROTOCOL_ERROR instead of the normal end. */
    void (*on_end)(void *ctx, const bl_action *end);
} bl_driver_ops;

typedef struct {
    bl_session_config session; /* tx_buf/tx_buf_size are filled by the driver */
    uint8_t *tx_buf;           /* frame scratch for the session */
    size_t tx_buf_size;
    uint8_t *wire_buf;         /* record scratch, >= tx_buf_size + 3 */
    size_t wire_buf_size;
    uint8_t *rx_buf;           /* frame assembly, >= max_rx_payload + 3 */
    size_t rx_buf_size;
} bl_driver_config;

typedef struct {
    bl_session session;
    bl_binding_rx rx;
    bl_msg_parser parser;
    bl_driver_ops ops;
    void *ctx;
    uint8_t *wire_buf;
    size_t wire_buf_size;
    uint8_t opened;
    uint8_t finished;      /* on_end has fired for the current session */
    uint8_t end_type;      /* bl_action_type of the closing action */
    uint8_t end_reset_reason;
    uint8_t end_error;
    uint8_t deferred_reset;/* reason to RESET once the current action is done */
    uint8_t delivering;    /* a message of the frame is not all with the app */
    uint32_t link;         /* changes when the link is reported lost or closed */
} bl_driver;

bl_result bl_driver_init(bl_driver *d, const bl_driver_config *cfg,
                         const bl_driver_ops *ops, void *ctx);

/* The Control channel is ready: send HELLO. */
bl_result bl_driver_start(bl_driver *d, uint16_t xid, uint32_t now_ms);

/* Bytes arrived from the stream (any fragmentation).  BL_ERROR_BUSY: called
 * from inside a hook, nothing was taken; feed the bytes again once the hook has
 * returned.  Any other error means the stream lost its framing: the session has
 * been ended, nothing more can be read from this link, and the app closes it
 * and calls bl_driver_link_lost(). */
bl_result bl_driver_feed(bl_driver *d, const uint8_t *bytes, size_t n);

/* Streams `size` bytes of the current logical message, splitting into frames
 * as the peer's max_rx_payload requires.  end_message/end_stream apply after
 * the last byte.  The caller never has to assemble a whole message.
 * BL_OK means every byte was handed to ops.send; if ops.send failed on the last
 * frame, on_end (already called) is what says so.
 *
 * BL_ERROR_STATE: the session ended before all of it was sent.  That covers one
 * call.  To send one message with several calls when ops.send may put a new link
 * in place of a broken one, compare d->link before each further call: once it has
 * changed, the rest would be the start of a message in the new session. */
bl_result bl_driver_send(bl_driver *d, const uint8_t *data, size_t size,
                         int end_message, int end_stream);

/* Closes my direction (DATA_END_STREAM). */
bl_result bl_driver_close(bl_driver *d);
bl_result bl_driver_reset(bl_driver *d, uint8_t reason);
/* Tell the driver every time the transport is gone, whoever closed it and also
 * when no session is open: this is what makes the next link start on a record
 * boundary.  Either call may be made from inside a hook; what is left of the
 * bytes being fed is then dropped.
 *
 * The transport failed (error, reset), or the app closed it itself. */
bl_result bl_driver_link_lost(bl_driver *d);
/* The peer closed the transport in an orderly way (TCP FIN, recv() == 0).
 * Inside a record this counts as a lost link: the rest never came. */
bl_result bl_driver_link_closed(bl_driver *d);
bl_result bl_driver_tick(bl_driver *d, uint32_t now_ms);

#ifdef __cplusplus
}
#endif
