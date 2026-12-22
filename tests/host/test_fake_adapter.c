/*
 * Full fake-adapter traces: the driver (stream binding + session reducer +
 * Message parser) against a scripted Host, with no sockets or clocks.
 * "connect -> session -> idle" is the trace PROTOCOL.md 15.1 asks for; the BLE
 * "advertise" half belongs to the future GATT adapter.
 */
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <bl_driver.h>
#include <fake_host.h>

#define NODE_ID UINT64_C(0x0102030405060708)

typedef struct {
    fake_host host;
    bl_driver drv;
    uint8_t tx[64];
    uint8_t wire[80];
    uint8_t rx[40];
    uint16_t pending[8];
    bl_msg_client client;
    /* what the app saw */
    int opened;
    int ends;
    bl_action last_end;
    int status_seen;
    bl_msg_header headers[8];
    int header_count;
    uint8_t payload[512];
    size_t payload_len;
    int message_ends;
    /* fault injection */
    int fail_send_after; /* -1 = never */
    int sends;
    size_t sent_bytes;
    /* what a test does from inside a hook */
    void (*in_msg)(void *r, const bl_msg_event *ev);
    void (*in_end)(void *r);
    void (*in_data)(void *r);
    uint8_t data_reason; /* what on_data answers */
    int data_calls;
    int hook_calls;
} rig;

static int rig_send(void *ctx, const uint8_t *bytes, size_t n)
{
    rig *r = (rig *)ctx;

    if (r->fail_send_after >= 0 && r->sends >= r->fail_send_after) {
        return 1;
    }
    r->sends++;
    r->sent_bytes += n;
    fh_receive(&r->host, bytes, n);
    return 0;
}

static void rig_on_open(void *ctx, const bl_action *a)
{
    rig *r = (rig *)ctx;

    r->opened++;
    assert(a->peer_node_id == r->host.node_id);
}

static void rig_on_msg(void *ctx, const bl_msg_event *ev)
{
    rig *r = (rig *)ctx;

    if (ev->kind == BL_MSG_EV_HEADER) {
        assert(r->header_count < 8);
        r->headers[r->header_count++] = ev->header;
        r->payload_len = 0u;
    } else if (ev->kind == BL_MSG_EV_PAYLOAD) {
        assert(r->payload_len + ev->size <= sizeof(r->payload));
        memcpy(r->payload + r->payload_len, ev->data, ev->size);
        r->payload_len += ev->size;
    } else if (ev->kind == BL_MSG_EV_END) {
        r->message_ends++;
        if (r->headers[r->header_count - 1].cmd == BORROWLINK_MSG_ACK) {
            assert(bl_msg_client_release_id(
                       &r->client, r->headers[r->header_count - 1].id) ==
                   BL_OK);
        }
    }
    if (r->in_msg != NULL) {
        r->in_msg(r, ev);
    }
}

static uint8_t rig_on_data(void *ctx, const uint8_t *data, size_t size,
                           int end_message, int end_stream)
{
    rig *r = (rig *)ctx;

    (void)data;
    (void)size;
    (void)end_message;
    (void)end_stream;
    r->data_calls++;
    if (r->in_data != NULL) {
        r->in_data(r);
    }
    return r->data_reason;
}

static void rig_on_status(void *ctx, const uint8_t *d, size_t n)
{
    rig *r = (rig *)ctx;

    (void)d;
    (void)n;
    r->status_seen++;
}

static void rig_on_end(void *ctx, const bl_action *a)
{
    rig *r = (rig *)ctx;

    r->ends++;
    r->last_end = *a;
    if (r->in_end != NULL) {
        r->in_end(r);
    }
}

static void rig_init(rig *r, int keep, uint16_t host_max_rx, uint16_t my_max_rx)
{
    bl_driver_config c;
    bl_driver_ops ops;

    memset(r, 0, sizeof(*r));
    fh_init(&r->host, host_max_rx);
    r->fail_send_after = -1;
    memset(&c, 0, sizeof(c));
    c.session.role = BL_ROLE_INITIATOR;
    c.session.profile = BORROWLINK_PROFILE_MESSAGE;
    c.session.delivery = BORROWLINK_DELIVERY_RELIABLE;
    c.session.keep_connected = (uint8_t)keep;
    c.session.node_id = NODE_ID;
    c.session.max_rx_payload = my_max_rx;
    c.session.max_message_size = 400u;
    c.tx_buf = r->tx;
    c.tx_buf_size = sizeof(r->tx);
    c.wire_buf = r->wire;
    c.wire_buf_size = sizeof(r->wire);
    c.rx_buf = r->rx;
    c.rx_buf_size = sizeof(r->rx);
    memset(&ops, 0, sizeof(ops));
    ops.send = rig_send;
    ops.on_open = rig_on_open;
    ops.on_msg = rig_on_msg;
    ops.on_status = rig_on_status;
    ops.on_end = rig_on_end;
    assert(bl_driver_init(&r->drv, &c, &ops, r) == BL_OK);
    assert(bl_msg_client_init(&r->client, r->pending, 8u) == BL_OK);
}

/* Moves everything the host queued into the driver, `step` bytes at a time. */
static void pump(rig *r, size_t step)
{
    uint8_t buf[64];

    assert(step <= sizeof(buf));
    while (r->host.out_len != 0u) {
        size_t n = fh_take(&r->host, buf, step);

        assert(bl_driver_feed(&r->drv, buf, n) == BL_OK);
    }
}

static void send_publish(rig *r, uint16_t topic, const uint8_t *payload,
                         size_t n, size_t piece)
{
    bl_msg_header h;
    uint8_t hb[BORROWLINK_MSG_HEADER_MAX];
    size_t hw = 0u;
    size_t off = 0u;
    uint16_t id = 0u;

    assert(bl_msg_client_alloc_id(&r->client, &id) == BL_OK);
    memset(&h, 0, sizeof(h));
    h.cmd = BORROWLINK_MSG_PUBLISH;
    h.id = id;
    h.topic = topic;
    assert(bl_msg_header_encode(hb, sizeof(hb), &hw, &h) == BL_OK);
    /* header, then the payload in pieces: no whole-message buffer exists */
    assert(bl_driver_send(&r->drv, hb, hw, 0, 0) == BL_OK);
    while (off < n) {
        size_t p = n - off < piece ? n - off : piece;

        assert(bl_driver_send(&r->drv, payload + off, p, off + p == n, 0) ==
               BL_OK);
        off += p;
    }
    if (n == 0u) {
        assert(bl_driver_send(&r->drv, NULL, 0u, 1, 0) == BL_OK);
    }
}

static void host_send_ack(rig *r, uint16_t id, uint8_t status, size_t chunk)
{
    bl_msg_header h;
    uint8_t b[4];
    size_t w = 0u;

    memset(&h, 0, sizeof(h));
    h.cmd = BORROWLINK_MSG_ACK;
    h.id = id;
    h.status = status;
    assert(bl_msg_header_encode(b, sizeof(b), &w, &h) == BL_OK);
    fh_send_message(&r->host, b, w, chunk);
}

static void host_send_deliver(rig *r, uint16_t id, uint16_t topic,
                              const uint8_t *payload, size_t n, size_t chunk)
{
    uint8_t buf[300];
    bl_msg_header h;
    size_t w = 0u;

    memset(&h, 0, sizeof(h));
    h.cmd = BORROWLINK_MSG_DELIVER;
    h.id = id;
    h.source_node_id = UINT64_C(0x00000000000000aa);
    h.topic = topic;
    assert(bl_msg_header_encode(buf, sizeof(buf), &w, &h) == BL_OK);
    memcpy(buf + w, payload, n);
    fh_send_message(&r->host, buf, w + n, chunk);
}

static void connect_and_open(rig *r, size_t step)
{
    assert(bl_driver_start(&r->drv, 0x4242u, 100u) == BL_OK);
    assert(r->host.frame_count == 1u);
    assert(r->host.frames[0].opcode == BORROWLINK_OPCODE_HELLO);
    assert(r->host.frames[0].channel == BL_CHANNEL_CONTROL);
    assert(r->host.frames[0].seq == 0u);
    pump(r, step);
    assert(r->opened == 1);
}

/* ------------------------------------------------------------ scenarios */

static void happy_path(size_t step, int keep)
{
    rig r;
    uint8_t payload[100];
    uint8_t rpc[70];
    uint8_t got[256];
    size_t got_len = 0u;
    size_t i;

    for (i = 0u; i < sizeof(payload); ++i) {
        payload[i] = (uint8_t)(i * 3u + 1u);
    }
    for (i = 0u; i < sizeof(rpc); ++i) {
        rpc[i] = (uint8_t)(0xa0u + i);
    }
    rig_init(&r, keep, 16u, 32u);
    connect_and_open(&r, step);
    assert(r.host.hello.xid == 0x4242u);
    assert(r.host.hello.profile == BORROWLINK_PROFILE_MESSAGE);
    assert(r.host.hello.node_id == NODE_ID);
    assert(r.host.hello.max_rx_payload == 32u);
    assert(r.drv.session.peer_max_rx == 16u);

    /* node -> host: a 105-byte PUBLISH sent in 16-byte frames */
    send_publish(&r, 0x0001u, payload, sizeof(payload), 37u);
    assert(fh_messages(&r.host, 0u, got, sizeof(got), &got_len) == 1u);
    assert(got_len == 5u + sizeof(payload));
    assert(got[0] == BORROWLINK_MSG_PUBLISH && got[3] == 0x00 && got[4] == 0x01);
    assert(memcmp(got + 5, payload, sizeof(payload)) == 0);
    for (i = 1u; i < r.host.frame_count; ++i) {
        assert(r.host.frames[i].payload_size <= 16u);
        assert(r.host.frames[i].channel == BL_CHANNEL_RELIABLE);
    }
    assert(bl_msg_client_is_pending(&r.client, 1u));

    /* host -> node: ACK and a DELIVER with a 70-byte payload (3 frames) */
    host_send_ack(&r, 1u, BORROWLINK_ACK_ACCEPTED, 2u);
    host_send_deliver(&r, 9u, 0x0002u, rpc, sizeof(rpc), 29u);
    pump(&r, step);
    assert(r.message_ends == 2);
    assert(r.header_count == 2);
    assert(r.headers[0].cmd == BORROWLINK_MSG_ACK && r.headers[0].id == 1u);
    assert(r.headers[1].cmd == BORROWLINK_MSG_DELIVER &&
           r.headers[1].id == 9u && r.headers[1].topic == 0x0002u);
    assert(r.payload_len == sizeof(rpc) &&
           memcmp(r.payload, rpc, sizeof(rpc)) == 0);
    assert(r.client.count == 0u);

    /* node answers: ACK of the DELIVER, then a reply PUBLISH */
    {
        bl_msg_header h;
        uint8_t ab[4];
        size_t w = 0u;

        memset(&h, 0, sizeof(h));
        h.cmd = BORROWLINK_MSG_ACK;
        h.id = 9u;
        assert(bl_msg_header_encode(ab, sizeof(ab), &w, &h) == BL_OK);
        assert(bl_driver_send(&r.drv, ab, w, 1, 0) == BL_OK);
    }
    send_publish(&r, 0x0003u, NULL, 0u, 8u); /* zero-length payload */
    assert(fh_messages(&r.host, 3u, NULL, 0u, NULL) == 3u);
    assert(r.host.protocol_errors == 0);

    /* orderly close: node first, then the host */
    assert(r.ends == 0);
    assert(bl_driver_close(&r.drv) == BL_OK);
    assert(r.host.frames[r.host.frame_count - 1u].opcode ==
           BORROWLINK_OPCODE_DATA_END_STREAM);
    assert(r.ends == 0 && r.drv.session.phase == BL_PHASE_ACTIVE);
    fh_send(&r.host, BL_CHANNEL_RELIABLE, BORROWLINK_OPCODE_DATA_END_STREAM,
            NULL, 0u);
    pump(&r, step);
    assert(r.ends == 1);
    assert(r.last_end.type == (keep ? BL_ACT_SET_LINK_IDLE : BL_ACT_DISCONNECT));
    assert(r.drv.finished == 1u && r.drv.session.phase == BL_PHASE_IDLE);
    assert(r.host.protocol_errors == 0);

    /* the link is idle: a second session reuses it, sequence numbers restart */
    r.host.frame_count = 0u;
    r.opened = 0;
    r.header_count = 0;
    assert(bl_driver_start(&r.drv, 0x4343u, 500u) == BL_OK);
    assert(r.host.frames[0].seq == 0u && r.host.hello.xid == 0x4343u);
    pump(&r, step);
    assert(r.opened == 1);
    assert(bl_driver_send(&r.drv, (const uint8_t *)"\x03\x00\x01\x00\x01", 5u, 1,
                          0) == BL_OK);
    assert(r.host.frames[1].seq == 1u);
    assert(r.host.protocol_errors == 0);
}

static void test_happy_path_all_fragmentations(void)
{
    size_t step;

    for (step = 1u; step <= 64u; step += (step < 9u ? 1u : 11u)) {
        happy_path(step, 1);
        happy_path(step, 0);
    }
}

static void test_host_closes_first(void)
{
    rig r;

    rig_init(&r, 1, 32u, 32u);
    connect_and_open(&r, 7u);
    fh_send(&r.host, BL_CHANNEL_RELIABLE, BORROWLINK_OPCODE_DATA_END_STREAM,
            NULL, 0u);
    pump(&r, 5u);
    assert(r.ends == 0);
    assert(bl_driver_send(&r.drv, (const uint8_t *)"\x05\x00\x01\x00", 4u, 1, 0) ==
           BL_OK); /* still allowed to speak */
    assert(bl_driver_close(&r.drv) == BL_OK);
    assert(r.ends == 1 && r.last_end.type == BL_ACT_SET_LINK_IDLE);
    assert(bl_driver_send(&r.drv, NULL, 0u, 0, 1) == BL_ERROR_STATE);
}

static void test_host_closes_the_transport_instead_of_end_stream(void)
{
    rig r;

    /* EdgeWeave's Hub answers our DATA_END_STREAM by closing the TCP
     * connection (docs/draft-3-proposal.md 1.3: "or the TCP connection is
     * closed"). That counts as the Host's end of stream. */
    rig_init(&r, 0, 32u, 32u);
    connect_and_open(&r, 7u);
    assert(bl_driver_close(&r.drv) == BL_OK);
    assert(r.ends == 0);
    assert(bl_driver_link_closed(&r.drv) == BL_OK);
    assert(r.ends == 1 && r.last_end.type == BL_ACT_DISCONNECT);
    assert(r.last_end.error == BL_ERR_NONE);

    /* a close before I finished is an error */
    rig_init(&r, 0, 32u, 32u);
    connect_and_open(&r, 7u);
    assert(bl_driver_link_closed(&r.drv) == BL_OK);
    assert(r.ends == 1 && r.last_end.error == BL_ERR_TRANSPORT);
}

static void test_peer_reset_and_status(void)
{
    rig r;
    uint8_t reason = BORROWLINK_RESET_NO_NETWORK;
    uint8_t status[] = {0x00, 0x01};

    rig_init(&r, 1, 32u, 32u);
    connect_and_open(&r, 3u);
    fh_send(&r.host, BL_CHANNEL_CONTROL, BORROWLINK_OPCODE_STATUS, status, 2u);
    pump(&r, 4u);
    assert(r.status_seen == 1 && r.ends == 0);
    fh_send(&r.host, BL_CHANNEL_CONTROL, BORROWLINK_OPCODE_RESET, &reason, 1u);
    pump(&r, 4u);
    assert(r.ends == 1 && r.last_end.type == BL_ACT_SESSION_RESET);
    assert(r.last_end.local == 0u && r.last_end.reset_reason == reason);
    assert(r.last_end.error == BL_ERR_TRANSPORT);
}

static void test_handshake_refused(void)
{
    rig r;
    uint8_t reason = BORROWLINK_RESET_UNSUPPORTED_PROFILE;

    rig_init(&r, 1, 32u, 32u);
    r.host.auto_accept = 0u;
    assert(bl_driver_start(&r.drv, 0x1111u, 0u) == BL_OK);
    fh_queue_frame(&r.host, BL_CHANNEL_CONTROL, 0u, BORROWLINK_OPCODE_RESET,
                   &reason, 1u);
    pump(&r, 6u);
    assert(r.opened == 0 && r.ends == 1);
    assert(r.last_end.reset_reason == BORROWLINK_RESET_UNSUPPORTED_PROFILE);
    assert(bl_driver_send(&r.drv, NULL, 0u, 1, 0) == BL_ERROR_STATE);
}

static void test_handshake_timeout(void)
{
    rig r;
    bl_driver_config c;
    bl_driver_ops ops;

    rig_init(&r, 1, 32u, 32u);
    /* rebuild with a timeout */
    memset(&c, 0, sizeof(c));
    c.session.role = BL_ROLE_INITIATOR;
    c.session.profile = BORROWLINK_PROFILE_MESSAGE;
    c.session.node_id = NODE_ID;
    c.session.max_rx_payload = 32u;
    c.session.handshake_timeout_ms = 2000u;
    c.tx_buf = r.tx;
    c.tx_buf_size = sizeof(r.tx);
    c.wire_buf = r.wire;
    c.wire_buf_size = sizeof(r.wire);
    c.rx_buf = r.rx;
    c.rx_buf_size = sizeof(r.rx);
    memset(&ops, 0, sizeof(ops));
    ops.send = rig_send;
    ops.on_end = rig_on_end;
    assert(bl_driver_init(&r.drv, &c, &ops, &r) == BL_OK);
    r.host.auto_accept = 0u;
    assert(bl_driver_start(&r.drv, 0x2222u, 1000u) == BL_OK);
    assert(bl_driver_tick(&r.drv, 2999u) == BL_OK && r.ends == 0);
    assert(bl_driver_tick(&r.drv, 3000u) == BL_OK && r.ends == 1);
    assert(r.last_end.error == BL_ERR_TIMEOUT);
}

static void test_node_violations_are_reset_by_the_node(void)
{
    rig r;

    /* seq gap from the host */
    rig_init(&r, 1, 32u, 32u);
    connect_and_open(&r, 8u);
    fh_queue_frame(&r.host, BL_CHANNEL_RELIABLE, 5u,
                   BORROWLINK_OPCODE_DATA_END_MESSAGE, (const uint8_t *)"\x05", 1u);
    pump(&r, 8u);
    assert(r.ends == 1 && r.last_end.local == 1u);
    assert(r.last_end.reset_reason == BORROWLINK_RESET_PROTOCOL_ERROR);
    assert(r.host.frames[r.host.frame_count - 1u].opcode ==
           BORROWLINK_OPCODE_RESET);

    /* a record longer than max_rx_payload + 3 (LIMIT_EXCEEDED) */
    rig_init(&r, 1, 32u, 32u);
    connect_and_open(&r, 8u);
    {
        uint8_t big[40];

        memset(big, 0, sizeof(big));
        fh_queue_frame(&r.host, BL_CHANNEL_RELIABLE, 1u,
                       BORROWLINK_OPCODE_DATA, big, sizeof(big));
        /* the binding rx buffer holds max_rx_payload + 3 = 35 bytes */
        {
            uint8_t chunk[64];
            size_t n = fh_take(&r.host, chunk, sizeof(chunk));

            assert(bl_driver_feed(&r.drv, chunk, n) ==
                   BL_ERROR_LIMIT_EXCEEDED);
        }
    }
    assert(r.ends == 1);
    assert(r.last_end.reset_reason == BORROWLINK_RESET_LIMIT_EXCEEDED);

    /* an unknown Message command */
    rig_init(&r, 1, 32u, 32u);
    connect_and_open(&r, 8u);
    fh_send_message(&r.host, (const uint8_t *)"\x7f\x00\x00", 3u, 8u);
    pump(&r, 8u);
    assert(r.ends == 1);
    assert(r.last_end.reset_reason == BORROWLINK_RESET_PROTOCOL_ERROR);

    /* the peer ends its stream in the middle of a message */
    rig_init(&r, 1, 32u, 32u);
    connect_and_open(&r, 8u);
    fh_send(&r.host, BL_CHANNEL_RELIABLE, BORROWLINK_OPCODE_DATA_END_STREAM,
            (const uint8_t *)"\x03\x00", 2u);
    pump(&r, 8u);
    assert(r.ends == 1);
    assert(r.last_end.reset_reason == BORROWLINK_RESET_PROTOCOL_ERROR);

    /* a frame on the wrong characteristic */
    rig_init(&r, 1, 32u, 32u);
    connect_and_open(&r, 8u);
    fh_send(&r.host, BL_CHANNEL_CONTROL, BORROWLINK_OPCODE_DATA_END_MESSAGE,
            NULL, 0u);
    pump(&r, 8u);
    assert(r.ends == 1);
    assert(r.last_end.reset_reason == BORROWLINK_RESET_PROTOCOL_ERROR);
}

static void test_transport_failures(void)
{
    rig r;

    /* the socket refuses the HELLO */
    rig_init(&r, 1, 32u, 32u);
    r.fail_send_after = 0;
    assert(bl_driver_start(&r.drv, 0x1u, 0u) == BL_OK);
    assert(r.ends == 1 && r.last_end.error == BL_ERR_TRANSPORT);

    /* the socket dies after the handshake */
    rig_init(&r, 1, 32u, 32u);
    connect_and_open(&r, 8u);
    r.fail_send_after = r.sends;
    assert(bl_driver_send(&r.drv, (const uint8_t *)"\x05\x00\x01\x00", 4u, 1, 0) ==
           BL_OK);
    assert(r.ends == 1 && r.last_end.error == BL_ERR_TRANSPORT);
    assert(r.drv.session.phase == BL_PHASE_IDLE);

    /* the connection drops while ACTIVE */
    rig_init(&r, 1, 32u, 32u);
    connect_and_open(&r, 8u);
    assert(bl_driver_link_lost(&r.drv) == BL_OK);
    assert(r.ends == 1 && r.last_end.error == BL_ERR_TRANSPORT &&
           r.last_end.local == 0u);
    assert(bl_driver_link_lost(&r.drv) == BL_OK); /* idempotent */
    assert(r.ends == 1);
}

static void test_local_reset(void)
{
    rig r;

    rig_init(&r, 1, 32u, 32u);
    connect_and_open(&r, 8u);
    assert(bl_driver_reset(&r.drv, BORROWLINK_RESET_BUSY) == BL_OK);
    assert(r.host.frames[r.host.frame_count - 1u].opcode ==
           BORROWLINK_OPCODE_RESET);
    assert(r.ends == 1 && r.last_end.reset_reason == BORROWLINK_RESET_BUSY);
}

static void test_driver_init_validation(void)
{
    rig r;
    bl_driver_config c;
    bl_driver_ops ops;

    rig_init(&r, 1, 32u, 32u);
    memset(&c, 0, sizeof(c));
    memset(&ops, 0, sizeof(ops));
    ops.send = rig_send;
    c.session.role = BL_ROLE_INITIATOR;
    c.session.profile = BORROWLINK_PROFILE_MESSAGE;
    c.session.node_id = NODE_ID;
    c.session.max_rx_payload = 32u;
    c.tx_buf = r.tx;
    c.tx_buf_size = sizeof(r.tx);
    c.wire_buf = r.wire;
    c.wire_buf_size = sizeof(r.tx) + 2u; /* needs +3 */
    c.rx_buf = r.rx;
    c.rx_buf_size = sizeof(r.rx);
    assert(bl_driver_init(&r.drv, &c, &ops, &r) == BL_ERROR_BUFFER_TOO_SMALL);
    c.wire_buf_size = sizeof(r.tx) + 3u;
    assert(bl_driver_init(&r.drv, &c, &ops, &r) == BL_OK);
    c.rx_buf_size = 34u; /* needs max_rx + 3 = 35 */
    assert(bl_driver_init(&r.drv, &c, &ops, &r) == BL_ERROR_BUFFER_TOO_SMALL);
    ops.send = NULL;
    c.rx_buf_size = sizeof(r.rx);
    assert(bl_driver_init(&r.drv, &c, &ops, &r) == BL_ERROR_ARGUMENT);
}

/* ------------------------------------------------ the link goes away */

/* The adapter opened a new connection: the Host starts from nothing too. */
static void reconnect(rig *r)
{
    uint16_t accept_max_rx = r->host.accept_max_rx;

    fh_init(&r->host, accept_max_rx);
    assert(bl_driver_start(&r->drv, 0x4343u, 900u) == BL_OK);
    assert(r->host.frame_count == 1u);
    assert(r->host.frames[0].opcode == BORROWLINK_OPCODE_HELLO);
}

static void open_again(rig *r)
{
    int before = r->opened;

    reconnect(r);
    pump(r, 64u);
    assert(r->opened == before + 1);
    assert(bl_driver_send(&r->drv, (const uint8_t *)"\x05\x00\x01\x00", 4u, 1,
                          0) == BL_OK);
    assert(r->host.protocol_errors == 0);
}

static void test_a_new_connection_starts_on_a_record_boundary(void)
{
    static const uint8_t part[] = {BL_CHANNEL_RELIABLE, 0x00, 0x08, 0x00, 0x01};
    static const uint8_t broken[] = {0x07, 0x00, 0x08};
    size_t cut;
    rig r;

    for (cut = 1u; cut <= sizeof(part); ++cut) {
        /* the connection drops inside a record */
        rig_init(&r, 1, 32u, 32u);
        connect_and_open(&r, 8u);
        assert(bl_driver_feed(&r.drv, part, cut) == BL_OK);
        assert(bl_driver_link_lost(&r.drv) == BL_OK);
        assert(r.ends == 1);
        open_again(&r);

        /* ... or is closed there */
        rig_init(&r, 1, 32u, 32u);
        connect_and_open(&r, 8u);
        assert(bl_driver_feed(&r.drv, part, cut) == BL_OK);
        assert(bl_driver_link_closed(&r.drv) == BL_OK);
        assert(r.ends == 1);
        open_again(&r);

        /* ... or the session was over before those bytes came */
        rig_init(&r, 1, 32u, 32u);
        connect_and_open(&r, 8u);
        assert(bl_driver_reset(&r.drv, BORROWLINK_RESET_BUSY) == BL_OK);
        assert(bl_driver_feed(&r.drv, part, cut) == BL_OK);
        assert(bl_driver_link_lost(&r.drv) == BL_OK);
        assert(r.ends == 1);
        open_again(&r);
    }

    /* a stream that lost its framing is dead until the link is gone */
    rig_init(&r, 1, 32u, 32u);
    connect_and_open(&r, 8u);
    assert(bl_driver_feed(&r.drv, broken, sizeof(broken)) ==
           BL_ERROR_MALFORMED);
    assert(r.ends == 1);
    assert(bl_driver_feed(&r.drv, part, sizeof(part)) == BL_ERROR_STATE);
    assert(bl_driver_link_lost(&r.drv) == BL_OK);
    assert(r.ends == 1);
    open_again(&r);
}

/* A session that ends on a kept link does not touch the record being read. */
static void test_a_new_session_keeps_the_record_being_read(void)
{
    uint8_t buf[8];
    size_t n;
    rig r;

    rig_init(&r, 1, 32u, 32u);
    connect_and_open(&r, 8u);
    fh_send(&r.host, BL_CHANNEL_RELIABLE, BORROWLINK_OPCODE_DATA, NULL, 0u);
    n = fh_take(&r.host, buf, 4u);
    assert(bl_driver_feed(&r.drv, buf, n) == BL_OK);
    assert(bl_driver_reset(&r.drv, BORROWLINK_RESET_BUSY) == BL_OK);
    n = fh_take(&r.host, buf, sizeof(buf));
    assert(bl_driver_feed(&r.drv, buf, n) == BL_OK); /* late frame: ignored */
    assert(bl_driver_start(&r.drv, 0x4343u, 900u) == BL_OK);
    pump(&r, 5u);
    assert(r.opened == 2);
}

static void test_transport_closed_inside_a_record(void)
{
    static const uint8_t part[] = {BL_CHANNEL_RELIABLE, 0x00, 0x08, 0x00, 0x01};
    size_t cut;

    /* I said goodbye, then the Host's last frame arrived cut: something the
     * Host sent is missing, so this is not the normal end. */
    for (cut = 1u; cut <= sizeof(part); ++cut) {
        rig r;

        rig_init(&r, 0, 32u, 32u);
        connect_and_open(&r, 8u);
        assert(bl_driver_close(&r.drv) == BL_OK);
        assert(bl_driver_feed(&r.drv, part, cut) == BL_OK);
        assert(bl_driver_link_closed(&r.drv) == BL_OK);
        assert(r.ends == 1 && r.last_end.type == BL_ACT_SESSION_RESET);
        assert(r.last_end.error == BL_ERR_TRANSPORT);
    }
}

static void lose_link_on_header(void *ctx, const bl_msg_event *ev)
{
    rig *r = (rig *)ctx;

    r->hook_calls++;
    if (ev->kind == BL_MSG_EV_HEADER) {
        assert(bl_driver_link_lost(&r->drv) == BL_OK);
    }
}

static void replace_link_on_header(void *ctx, const bl_msg_event *ev)
{
    rig *r = (rig *)ctx;

    r->hook_calls++;
    if (ev->kind == BL_MSG_EV_HEADER) {
        assert(bl_driver_link_lost(&r->drv) == BL_OK);
        reconnect(r);
    }
}

static void replace_link_on_data(void *ctx)
{
    rig *r = (rig *)ctx;

    assert(bl_driver_link_lost(&r->drv) == BL_OK);
    reconnect(r);
}

static void test_link_lost_inside_a_hook(void)
{
    uint8_t buf[128];
    size_t n;
    rig r;

    /* nothing more of the frame, nor of the bytes behind it, is delivered */
    rig_init(&r, 1, 32u, 32u);
    connect_and_open(&r, 8u);
    host_send_deliver(&r, 1u, 2u, (const uint8_t *)"abc", 3u, 32u);
    host_send_deliver(&r, 2u, 2u, (const uint8_t *)"def", 3u, 32u);
    n = fh_take(&r.host, buf, sizeof(buf));
    r.in_msg = lose_link_on_header;
    assert(bl_driver_feed(&r.drv, buf, n) == BL_OK);
    assert(r.hook_calls == 1 && r.header_count == 1 && r.message_ends == 0);
    assert(r.ends == 1 && r.last_end.error == BL_ERR_TRANSPORT);

    /* the hook also starts on a new link: old bytes stay out of the new
     * session, and the new session works */
    rig_init(&r, 1, 32u, 32u);
    connect_and_open(&r, 8u);
    host_send_deliver(&r, 1u, 2u, (const uint8_t *)"abc", 3u, 32u);
    host_send_deliver(&r, 2u, 2u, (const uint8_t *)"def", 3u, 32u);
    n = fh_take(&r.host, buf, sizeof(buf));
    r.in_msg = replace_link_on_header;
    assert(bl_driver_feed(&r.drv, buf, n) == BL_OK);
    assert(r.hook_calls == 1 && r.ends == 1);
    assert(r.host.frame_count == 1u); /* HELLO, and no RESET behind it */
    r.in_msg = NULL;
    pump(&r, 3u);
    assert(r.opened == 2 && r.ends == 1);
    host_send_deliver(&r, 3u, 2u, (const uint8_t *)"ghi", 3u, 4u);
    pump(&r, 3u);
    assert(r.message_ends == 1 && memcmp(r.payload, "ghi", 3u) == 0);
    assert(r.host.protocol_errors == 0);

    /* an on_data hook that refuses the payload of the old session */
    rig_init(&r, 1, 32u, 32u);
    r.drv.ops.on_data = rig_on_data;
    connect_and_open(&r, 8u);
    fh_send(&r.host, BL_CHANNEL_RELIABLE, BORROWLINK_OPCODE_DATA,
            (const uint8_t *)"x", 1u);
    n = fh_take(&r.host, buf, sizeof(buf));
    r.in_data = replace_link_on_data;
    r.data_reason = BORROWLINK_RESET_LIMIT_EXCEEDED;
    assert(bl_driver_feed(&r.drv, buf, n) == BL_OK);
    assert(r.data_calls == 1 && r.ends == 1);
    assert(r.host.frame_count == 1u);
    pump(&r, 3u);
    assert(r.opened == 2 && r.ends == 1);
}

static int send_replaces_the_link(void *ctx, const uint8_t *bytes, size_t n)
{
    rig *r = (rig *)ctx;

    (void)bytes;
    (void)n;
    r->hook_calls++;
    r->drv.ops.send = rig_send;
    assert(bl_driver_link_lost(&r->drv) == BL_OK);
    reconnect(r);
    pump(r, 64u);
    assert(r->opened == 2);
    return 1;
}

/* The rest of a message must not go out as the start of one in a new session. */
static void test_link_replaced_inside_a_send(void)
{
    static const uint8_t message[60] = {0x03, 0x00, 0x01, 0x00, 0x01};
    rig r;

    rig_init(&r, 1, 32u, 32u);
    connect_and_open(&r, 8u);
    r.drv.ops.send = send_replaces_the_link;
    assert(bl_driver_send(&r.drv, message, sizeof(message), 1, 0) ==
           BL_ERROR_STATE);
    assert(r.hook_calls == 1 && r.ends == 1);
    assert(r.host.frame_count == 1u); /* the new HELLO, nothing else */
    assert(r.drv.session.phase == BL_PHASE_ACTIVE);
}

static void lose_link_at(void *ctx, const bl_msg_event *ev)
{
    rig *r = (rig *)ctx;

    if (ev->kind == r->data_reason) { /* here: the event to do it at */
        assert(bl_driver_link_lost(&r->drv) == BL_OK);
    }
}

/* The Host's last frame closed the session, but the app has not seen all of it
 * when it loses the link: that is not the normal end. */
static void test_link_lost_inside_the_last_message(void)
{
    static const uint8_t kinds[] = {BL_MSG_EV_HEADER, BL_MSG_EV_PAYLOAD,
                                    BL_MSG_EV_END};
    uint8_t m[] = {BORROWLINK_MSG_DELIVER, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0xaa,
                   0, 2, 'a', 'b', 'c'};
    size_t i;

    for (i = 0u; i < 3u; ++i) {
        rig r;

        rig_init(&r, 1, 32u, 32u);
        connect_and_open(&r, 8u);
        assert(bl_driver_close(&r.drv) == BL_OK);
        r.in_msg = lose_link_at;
        r.data_reason = kinds[i];
        fh_send(&r.host, BL_CHANNEL_RELIABLE,
                BORROWLINK_OPCODE_DATA_END_MESSAGE_STREAM, m, sizeof(m));
        pump(&r, 64u);
        assert(r.ends == 1);
        if (kinds[i] == BL_MSG_EV_END) {
            assert(r.last_end.type == BL_ACT_DISCONNECT);
        } else {
            assert(r.last_end.type == BL_ACT_SESSION_RESET);
            assert(r.last_end.error == BL_ERR_TRANSPORT);
            assert(r.last_end.reset_reason == 0u && r.last_end.local == 0u);
        }
        r.in_msg = NULL;
        open_again(&r);
        assert(bl_driver_link_closed(&r.drv) == BL_OK);
        assert(r.ends == 2 && r.last_end.error == BL_ERR_TRANSPORT);
    }
}

/* What the app lost with the old link is no fault of the next session. */
static void test_a_lost_message_does_not_mark_the_next_session(void)
{
    rig r;

    rig_init(&r, 1, 32u, 32u);
    connect_and_open(&r, 8u);
    host_send_deliver(&r, 1u, 2u, (const uint8_t *)"abc", 3u, 32u);
    r.in_msg = lose_link_on_header;
    pump(&r, 64u);
    assert(r.ends == 1);
    r.in_msg = NULL;
    open_again(&r);
    assert(bl_driver_close(&r.drv) == BL_OK);
    fh_send(&r.host, BL_CHANNEL_RELIABLE, BORROWLINK_OPCODE_DATA_END_STREAM,
            NULL, 0u);
    pump(&r, 64u);
    assert(r.ends == 2 && r.last_end.type == BL_ACT_SET_LINK_IDLE);
}

/* The app has all there was of a message whose rest never comes: it is the
 * Host that broke it, not the link. */
static void test_a_message_the_host_leaves_unfinished(void)
{
    static const uint8_t m[] = {BORROWLINK_MSG_DELIVER, 0, 1, 0, 0, 0, 0, 0, 0, 0,
                                0xaa, 0, 2, 'a', 'b', 'c'};
    rig r;

    rig_init(&r, 1, 32u, 32u);
    connect_and_open(&r, 8u);
    assert(bl_driver_close(&r.drv) == BL_OK);
    fh_send(&r.host, BL_CHANNEL_RELIABLE, BORROWLINK_OPCODE_DATA, m, sizeof(m));
    fh_send(&r.host, BL_CHANNEL_RELIABLE, BORROWLINK_OPCODE_DATA_END_STREAM,
            NULL, 0u);
    pump(&r, 64u);
    assert(r.header_count == 1 && r.message_ends == 0);
    assert(r.ends == 1 && r.last_end.type == BL_ACT_SESSION_RESET);
    assert(r.last_end.local == 1u);
    assert(r.last_end.reset_reason == BORROWLINK_RESET_PROTOCOL_ERROR);
}

static void feed_in_msg(void *ctx, const bl_msg_event *ev)
{
    static const uint8_t other[] = {BL_CHANNEL_RELIABLE, 0x00, 0x12, 'Z', 'Z',
                                    'Z', 'Z', 'Z', 'Z', 'Z', 'Z', 'Z', 'Z',
                                    'Z', 'Z', 'Z', 'Z', 'Z', 'Z', 'Z'};
    static const uint8_t broken[] = {0x07, 0x00, 0x08};
    rig *r = (rig *)ctx;

    if (ev->kind == BL_MSG_EV_HEADER) {
        assert(bl_driver_feed(&r->drv, other, sizeof(other)) == BL_ERROR_BUSY);
        assert(bl_driver_feed(&r->drv, broken, sizeof(broken)) ==
               BL_ERROR_BUSY);
    }
}

/* The payload being delivered lies in the buffer the next record goes to. */
static void test_feed_inside_a_hook_is_refused(void)
{
    rig r;

    rig_init(&r, 1, 32u, 32u);
    connect_and_open(&r, 8u);
    r.in_msg = feed_in_msg;
    host_send_deliver(&r, 1u, 2u, (const uint8_t *)"abc", 3u, 32u);
    host_send_deliver(&r, 2u, 2u, (const uint8_t *)"def", 3u, 32u);
    pump(&r, 21u);
    assert(r.ends == 0 && r.message_ends == 2);
    assert(r.payload_len == 3u && memcmp(r.payload, "def", 3u) == 0);
}

static void replace_link_in_end(void *ctx)
{
    rig *r = (rig *)ctx;

    r->in_end = NULL;
    assert(bl_driver_link_lost(&r->drv) == BL_OK);
    reconnect(r);
}

/* An error means "close this link"; there is a new one already. */
static void test_a_feed_error_is_not_about_the_next_link(void)
{
    static const uint8_t broken[] = {0x07, 0x00, 0x08};
    rig r;

    rig_init(&r, 1, 32u, 32u);
    connect_and_open(&r, 8u);
    r.in_end = replace_link_in_end;
    assert(bl_driver_feed(&r.drv, broken, sizeof(broken)) == BL_OK);
    assert(r.ends == 1);
    pump(&r, 8u);
    assert(r.opened == 2 && r.ends == 1);
}

/* ------------------------------------------------ how a session ends */

static void test_a_broken_last_message_is_reported(void)
{
    static const uint8_t bad[] = {0x7f, 0x00, 0x00};
    size_t frames;
    int keep;
    rig r;

    for (keep = 0; keep <= 1; ++keep) {
        /* an unknown command in the Host's last frame: both directions are
         * closed, so nothing goes out, but the app must not see a clean end */
        rig_init(&r, keep, 32u, 32u);
        connect_and_open(&r, 8u);
        assert(bl_driver_close(&r.drv) == BL_OK);
        frames = r.host.frame_count;
        fh_send(&r.host, BL_CHANNEL_RELIABLE,
                BORROWLINK_OPCODE_DATA_END_MESSAGE_STREAM, bad, sizeof(bad));
        pump(&r, 8u);
        assert(r.ends == 1 && r.last_end.type == BL_ACT_SESSION_RESET);
        assert(r.last_end.reset_reason == BORROWLINK_RESET_PROTOCOL_ERROR);
        assert(r.last_end.error == BL_ERR_PROTOCOL && r.last_end.local == 1u);
        assert(r.drv.end_type == BL_ACT_SESSION_RESET);
        assert(r.drv.end_reset_reason == BORROWLINK_RESET_PROTOCOL_ERROR);
        assert(r.host.frame_count == frames);

        /* the Host's stream ends inside a message */
        rig_init(&r, keep, 32u, 32u);
        connect_and_open(&r, 8u);
        assert(bl_driver_close(&r.drv) == BL_OK);
        frames = r.host.frame_count;
        fh_send(&r.host, BL_CHANNEL_RELIABLE, BORROWLINK_OPCODE_DATA_END_STREAM,
                (const uint8_t *)"\x03\x00", 2u);
        pump(&r, 8u);
        assert(r.ends == 1 && r.last_end.type == BL_ACT_SESSION_RESET);
        assert(r.last_end.reset_reason == BORROWLINK_RESET_PROTOCOL_ERROR);
        assert(r.host.frame_count == frames);

        /* the next session does not inherit any of it */
        r.host.frame_count = 0u;
        assert(bl_driver_start(&r.drv, 0x4343u, 900u) == BL_OK);
        pump(&r, 8u);
        assert(r.opened == 2 && r.ends == 1);

        /* a profile with its own parser keeps its documented normal end */
        rig_init(&r, keep, 32u, 32u);
        r.drv.ops.on_data = rig_on_data;
        r.data_reason = BORROWLINK_RESET_LIMIT_EXCEEDED;
        connect_and_open(&r, 8u);
        assert(bl_driver_close(&r.drv) == BL_OK);
        fh_send(&r.host, BL_CHANNEL_RELIABLE,
                BORROWLINK_OPCODE_DATA_END_MESSAGE_STREAM, bad, sizeof(bad));
        pump(&r, 8u);
        assert(r.ends == 1);
        assert(r.last_end.type ==
               (keep ? BL_ACT_SET_LINK_IDLE : BL_ACT_DISCONNECT));
    }
}

/* ... and on_end, which says so, may already start on the next link: the RESET
 * that could not be sent is not for that one. */
static void test_a_broken_last_message_is_not_the_next_link_s(void)
{
    static const uint8_t bad[] = {0x7f, 0x00, 0x00};
    rig r;

    rig_init(&r, 1, 32u, 32u);
    connect_and_open(&r, 8u);
    assert(bl_driver_close(&r.drv) == BL_OK);
    r.in_end = replace_link_in_end;
    fh_send(&r.host, BL_CHANNEL_RELIABLE,
            BORROWLINK_OPCODE_DATA_END_MESSAGE_STREAM, bad, sizeof(bad));
    pump(&r, 64u);
    assert(r.last_end.reset_reason == BORROWLINK_RESET_PROTOCOL_ERROR);
    assert(r.opened == 2 && r.drv.session.phase == BL_PHASE_ACTIVE);
    assert(r.host.frame_count == 1u); /* HELLO, and no RESET behind it */
}

static void start_in_end(void *ctx)
{
    rig *r = (rig *)ctx;

    r->hook_calls++;
    assert(bl_driver_start(&r->drv, 0x4343u, 900u) == BL_ERROR_BUSY);
}

static void test_start_inside_on_end_is_refused(void)
{
    rig r;

    rig_init(&r, 1, 32u, 32u);
    connect_and_open(&r, 8u);
    r.in_end = start_in_end;
    assert(bl_driver_reset(&r.drv, BORROWLINK_RESET_BUSY) == BL_OK);
    assert(r.hook_calls == 1 && r.ends == 1);
    assert(r.drv.finished == 1u); /* the refused start changed nothing */
    assert(bl_driver_start(&r.drv, 0u, 900u) == BL_ERROR_ARGUMENT);
    assert(r.drv.finished == 1u);
    r.in_end = NULL;
    assert(bl_driver_start(&r.drv, 0x4343u, 900u) == BL_OK);
    assert(r.drv.finished == 0u);
}

/* ------------------------------------------------ the largest record */

static size_t big_sent;
static size_t big_records;

static int big_send(void *ctx, const uint8_t *bytes, size_t n)
{
    size_t frame = ((size_t)bytes[1] << 8) | bytes[2];

    (void)ctx;
    assert(n == frame + BORROWLINK_BINDING_HEADER_SIZE);
    big_records++;
    big_sent += frame - BORROWLINK_FRAME_HEADER_SIZE;
    return 0;
}

static void test_a_tx_buffer_larger_than_a_record(void)
{
    static uint8_t tx[70000];
    static uint8_t wire[70003];
    static uint8_t data[70000];
    rig r;
    bl_driver_config c;
    bl_driver_ops ops;

    rig_init(&r, 1, 0xffffu, 32u);
    memset(&c, 0, sizeof(c));
    memset(&ops, 0, sizeof(ops));
    ops.send = rig_send;
    ops.on_open = rig_on_open;
    ops.on_end = rig_on_end;
    c.session.role = BL_ROLE_INITIATOR;
    c.session.profile = BORROWLINK_PROFILE_MESSAGE;
    c.session.node_id = NODE_ID;
    c.session.max_rx_payload = 32u;
    c.tx_buf = tx;
    c.tx_buf_size = sizeof(tx);
    c.wire_buf = wire;
    c.wire_buf_size = sizeof(wire);
    c.rx_buf = r.rx;
    c.rx_buf_size = sizeof(r.rx);
    assert(bl_driver_init(&r.drv, &c, &ops, &r) == BL_OK);
    connect_and_open(&r, 8u);
    r.drv.ops.send = big_send;
    big_sent = 0u;
    big_records = 0u;
    assert(bl_driver_send(&r.drv, data, sizeof(data), 1, 0) == BL_OK);
    assert(r.ends == 0);
    assert(big_sent == sizeof(data) && big_records == 2u);
}

int main(void)
{
    test_happy_path_all_fragmentations();
    test_host_closes_first();
    test_host_closes_the_transport_instead_of_end_stream();
    test_peer_reset_and_status();
    test_handshake_refused();
    test_handshake_timeout();
    test_node_violations_are_reset_by_the_node();
    test_transport_failures();
    test_local_reset();
    test_driver_init_validation();
    test_a_new_connection_starts_on_a_record_boundary();
    test_a_new_session_keeps_the_record_being_read();
    test_transport_closed_inside_a_record();
    test_link_lost_inside_a_hook();
    test_link_replaced_inside_a_send();
    test_link_lost_inside_the_last_message();
    test_a_lost_message_does_not_mark_the_next_session();
    test_a_message_the_host_leaves_unfinished();
    test_a_broken_last_message_is_not_the_next_link_s();
    test_feed_inside_a_hook_is_refused();
    test_a_feed_error_is_not_about_the_next_link();
    test_a_broken_last_message_is_reported();
    test_start_inside_on_end_is_refused();
    test_a_tx_buffer_larger_than_a_record();
    return 0;
}
