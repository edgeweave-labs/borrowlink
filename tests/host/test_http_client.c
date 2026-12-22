/*
 * HTTP profile, initiator side: the driver (stream binding + session reducer +
 * bl_http_client) against a scripted Host.  A whole request/response exchange
 * in every fragmentation, the request bytes the Host sees, and every way the
 * response can go wrong (limits, truncation, the peer's RESET, a broken head).
 */
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <bl_http_client.h>
#include <fake_host.h>

#define NODE_ID UINT64_C(0x0102030405060708)
#define URL "http://example.com/a"
#define HDR "Accept: */*"

/* PROTOCOL.md 9.1: the request head of a GET and a response head (status 200). */
static const uint8_t G_REQUEST[] = {
    0x01, 0x00, 0x14, 0x00, 0x0b,
    0x68, 0x74, 0x74, 0x70, 0x3a, 0x2f, 0x2f, 0x65, 0x78, 0x61,
    0x6d, 0x70, 0x6c, 0x65, 0x2e, 0x63, 0x6f, 0x6d, 0x2f, 0x61,
    0x41, 0x63, 0x63, 0x65, 0x70, 0x74, 0x3a, 0x20, 0x2a, 0x2f, 0x2a
};
static const uint8_t G_RESPONSE_HEAD[] = {
    0x00, 0xc8, 0x00, 0x18,
    0x43, 0x6f, 0x6e, 0x74, 0x65, 0x6e, 0x74, 0x2d, 0x54, 0x79, 0x70, 0x65,
    0x3a, 0x20, 0x74, 0x65, 0x78, 0x74, 0x2f, 0x70, 0x6c, 0x61, 0x69, 0x6e
};

typedef struct rig rig;
struct rig {
    fake_host host;
    bl_driver drv;
    uint8_t tx[64];
    uint8_t wire[80];
    uint8_t rx[600];
    uint8_t head[256];
    uint8_t scratch[256];
    bl_http_rx hrx;
    bl_http_limits lim;
    int opened;
    int ends;
    bl_action last_end;
    int heads;
    int ended;
    uint16_t status;
    char headers[128];
    uint8_t body[1024];
    size_t body_len;
    void (*in_send)(rig *r);   /* what the app does inside a hook, once */
    void (*in_event)(rig *r);
    void (*in_end)(rig *r);
};

static void once(rig *r, void (**hook)(rig *r))
{
    void (*const run)(rig *r) = *hook;

    *hook = NULL;
    if (run != NULL) {
        run(r);
    }
}

static int rig_send(void *ctx, const uint8_t *bytes, size_t n)
{
    rig *r = (rig *)ctx;

    if (r->in_send != NULL) {
        once(r, &r->in_send);
        return 0; /* the bytes were for the old link */
    }
    fh_receive(&r->host, bytes, n);
    return 0;
}

static void rig_on_open(void *ctx, const bl_action *a)
{
    rig *r = (rig *)ctx;

    r->opened++;
    assert(a->peer_node_id == r->host.node_id);
}

static void rig_on_end(void *ctx, const bl_action *a)
{
    rig *r = (rig *)ctx;

    r->ends++;
    r->last_end = *a;
    once(r, &r->in_end);
}

static void rig_on_event(void *ctx, const bl_http_event *ev)
{
    rig *r = (rig *)ctx;

    if (ev->kind == BL_HTTP_EV_HEAD) {
        r->heads++;
        r->status = ev->response.status;
        assert(ev->response.headers_len < sizeof(r->headers));
        memcpy(r->headers, ev->response.headers, ev->response.headers_len);
        r->headers[ev->response.headers_len] = '\0';
    } else if (ev->kind == BL_HTTP_EV_BODY) {
        assert(r->heads == 1);
        assert(r->body_len + ev->size <= sizeof(r->body));
        memcpy(r->body + r->body_len, ev->data, ev->size);
        r->body_len += ev->size;
    } else if (ev->kind == BL_HTTP_EV_END) {
        r->ended++;
    }
    once(r, &r->in_event);
}

static uint8_t rig_on_data(void *ctx, const uint8_t *data, size_t size,
                           int end_message, int end_stream)
{
    rig *r = (rig *)ctx;

    (void)end_message;      /* the HTTP profile has no use for message boundaries */
    return bl_http_client_feed(&r->drv, &r->hrx, data, size, end_stream, rig_on_event, r);
}

static void rig_init2(rig *r, size_t max_body, uint16_t host_max_rx, uint16_t my_max_rx)
{
    bl_driver_config c;
    bl_driver_ops ops;

    memset(r, 0, sizeof(*r));
    fh_init(&r->host, host_max_rx);
    r->lim.max_url = 64u;
    r->lim.max_headers = 96u;
    r->lim.max_body = max_body;
    memset(&c, 0, sizeof(c));
    c.session.role = BL_ROLE_INITIATOR;
    c.session.profile = BORROWLINK_PROFILE_HTTP;
    c.session.delivery = BORROWLINK_DELIVERY_RELIABLE;
    c.session.node_id = NODE_ID;
    c.session.max_rx_payload = my_max_rx;
    c.tx_buf = r->tx;
    c.tx_buf_size = sizeof(r->tx);
    c.wire_buf = r->wire;
    c.wire_buf_size = sizeof(r->wire);
    c.rx_buf = r->rx;
    c.rx_buf_size = sizeof(r->rx);
    memset(&ops, 0, sizeof(ops));
    ops.send = rig_send;
    ops.on_open = rig_on_open;
    ops.on_data = rig_on_data;
    ops.on_end = rig_on_end;
    assert(bl_driver_init(&r->drv, &c, &ops, r) == BL_OK);
    assert(bl_http_rx_init(&r->hrx, 0, r->head, sizeof(r->head), &r->lim) == BL_OK);
}

static void rig_init(rig *r, size_t max_body)
{
    rig_init2(r, max_body, 48u, 32u);
}

static void pump(rig *r, size_t step)
{
    uint8_t buf[64];

    assert(step <= sizeof(buf));
    while (r->host.out_len != 0u) {
        size_t n = fh_take(&r->host, buf, step);

        assert(bl_driver_feed(&r->drv, buf, n) == BL_OK);
    }
}

/* Host: the response bytes as DATA frames of at most `chunk` bytes, the last one DATA_END_MESSAGE_STREAM. */
static void host_respond(rig *r, const uint8_t *bytes, size_t n, size_t chunk)
{
    size_t off = 0u;

    do {
        size_t p = n - off < chunk ? n - off : chunk;
        int last = off + p == n;

        fh_send(&r->host, BL_CHANNEL_RELIABLE,
                last ? BORROWLINK_OPCODE_DATA_END_MESSAGE_STREAM : BORROWLINK_OPCODE_DATA,
                bytes + off, p);
        off += p;
    } while (off < n);
}

static void connect_and_send(rig *r, uint8_t method, const uint8_t *body, size_t body_len)
{
    assert(bl_driver_start(&r->drv, 0x4242u, 100u) == BL_OK);
    assert(r->host.frame_count == 1u);
    assert(r->host.frames[0].opcode == BORROWLINK_OPCODE_HELLO);
    assert(r->host.hello.profile == BORROWLINK_PROFILE_HTTP);
    pump(r, 64u);
    assert(r->opened == 1);
    assert(bl_http_client_send(&r->drv, method, URL, strlen(URL), HDR, strlen(HDR), body, body_len,
                               &r->lim, r->scratch, sizeof(r->scratch)) == BL_OK);
}

/* the logical message the node sent after HELLO: head and body, one stream */
static size_t node_request(const rig *r, uint8_t *out, size_t cap)
{
    size_t len = 0u;

    assert(fh_messages(&r->host, 0u, out, cap, &len) == 1u);
    return len;
}

static void test_get_all_fragmentations(void)
{
    static const size_t chunks[] = {1u, 2u, 3u, 7u, 16u, 32u};
    uint8_t resp[64];
    size_t i;

    memcpy(resp, G_RESPONSE_HEAD, sizeof(G_RESPONSE_HEAD));
    memcpy(resp + sizeof(G_RESPONSE_HEAD), "hello, world", 12u);
    for (i = 0u; i < sizeof(chunks) / sizeof(chunks[0]); ++i) {
        size_t step;

        for (step = 1u; step <= 64u; step += 13u) {
            rig r;
            uint8_t sent[128];
            size_t sent_len;

            rig_init(&r, 256u);
            connect_and_send(&r, BL_HTTP_GET, NULL, 0u);
            sent_len = node_request(&r, sent, sizeof(sent));
            assert(sent_len == sizeof(G_REQUEST) && memcmp(sent, G_REQUEST, sent_len) == 0);
            /* the request direction is closed with the last byte: one stream, one message */
            assert(r.host.frames[r.host.frame_count - 1u].opcode == BORROWLINK_OPCODE_DATA_END_MESSAGE_STREAM);
            host_respond(&r, resp, sizeof(G_RESPONSE_HEAD) + 12u, chunks[i]);
            pump(&r, step);
            assert(r.heads == 1 && r.status == 200);
            assert(strcmp(r.headers, "Content-Type: text/plain") == 0);
            assert(r.body_len == 12u && memcmp(r.body, "hello, world", 12u) == 0);
            assert(r.ended == 1);
            assert(r.ends == 1 && r.last_end.type != BL_ACT_SESSION_RESET);
            assert(r.host.protocol_errors == 0);
        }
    }
}

static void test_empty_body_response(void)
{
    rig r;

    rig_init(&r, 256u);
    connect_and_send(&r, BL_HTTP_GET, NULL, 0u);
    host_respond(&r, G_RESPONSE_HEAD, sizeof(G_RESPONSE_HEAD), 9u);
    pump(&r, 5u);
    assert(r.heads == 1 && r.body_len == 0u && r.ended == 1 && r.ends == 1);
}

static void test_post_streams_head_then_body(void)
{
    rig r;
    uint8_t body[100];
    uint8_t sent[256];
    size_t sent_len, i;
    bl_http_request_view v;

    for (i = 0u; i < sizeof(body); ++i) {
        body[i] = (uint8_t)(i + 1u);
    }
    rig_init(&r, 256u);
    connect_and_send(&r, BL_HTTP_POST, body, sizeof(body));
    sent_len = node_request(&r, sent, sizeof(sent));
    assert(bl_http_decode_request(sent, sent_len, &v, &r.lim) == BL_OK);
    assert(v.method == BL_HTTP_POST && v.url_len == strlen(URL) && v.body_len == sizeof(body));
    assert(memcmp(v.body, body, sizeof(body)) == 0);
    /* no frame is larger than the Host's max_rx_payload (48) */
    for (i = 0u; i < r.host.frame_count; ++i) {
        assert(r.host.frames[i].payload_size <= 48u);
    }
    assert(r.host.frames[r.host.frame_count - 1u].opcode == BORROWLINK_OPCODE_DATA_END_MESSAGE_STREAM);
}

static void test_request_limits_send_nothing(void)
{
    static const uint8_t body[257] = {0};
    rig r;
    char url[80];

    rig_init(&r, 256u);
    assert(bl_driver_start(&r.drv, 0x4242u, 100u) == BL_OK);
    pump(&r, 64u);
    memset(url, 'a', sizeof(url));
    memcpy(url, "http://", 7u);
    assert(bl_http_client_send(&r.drv, BL_HTTP_GET, url, sizeof(url), NULL, 0u, NULL, 0u, &r.lim,
                               r.scratch, sizeof(r.scratch)) == BL_ERROR_LIMIT_EXCEEDED);
    assert(bl_http_client_send(&r.drv, BL_HTTP_GET, URL, strlen(URL), NULL, 0u, NULL, 0u, &r.lim,
                               r.scratch, 8u) == BL_ERROR_BUFFER_TOO_SMALL);
    assert(bl_http_client_send(&r.drv, 0x77, URL, strlen(URL), NULL, 0u, NULL, 0u, &r.lim, r.scratch,
                               sizeof(r.scratch)) == BL_ERROR_MALFORMED);
    /* the body counts too, before its head is on the wire */
    assert(bl_http_client_send(&r.drv, BL_HTTP_POST, URL, strlen(URL), NULL, 0u, body, 257u, &r.lim,
                               r.scratch, sizeof(r.scratch)) == BL_ERROR_LIMIT_EXCEEDED);
    assert(r.host.frame_count == 1u);       /* only HELLO went out */
    assert(bl_http_client_send(&r.drv, BL_HTTP_POST, URL, strlen(URL), NULL, 0u, body, 256u, &r.lim,
                               r.scratch, sizeof(r.scratch)) == BL_OK);
}

static void test_response_body_over_limit_is_reset(void)
{
    rig r;
    uint8_t resp[200];

    rig_init(&r, 20u);
    connect_and_send(&r, BL_HTTP_GET, NULL, 0u);
    memcpy(resp, G_RESPONSE_HEAD, sizeof(G_RESPONSE_HEAD));
    memset(resp + sizeof(G_RESPONSE_HEAD), 'x', 100u);
    host_respond(&r, resp, sizeof(G_RESPONSE_HEAD) + 100u, 30u);
    pump(&r, 64u);
    assert(r.ends == 1 && r.last_end.type == BL_ACT_SESSION_RESET && r.last_end.local == 1u);
    assert(r.last_end.reset_reason == BORROWLINK_RESET_LIMIT_EXCEEDED);
    assert(r.body_len <= 20u);              /* nothing past the limit was handed over */
    assert(r.ended == 0);
    /* the node told the Host */
    assert(r.host.frames[r.host.frame_count - 1u].opcode == BORROWLINK_OPCODE_RESET);
    assert(r.host.frames[r.host.frame_count - 1u].payload[0] == BORROWLINK_RESET_LIMIT_EXCEEDED);
}

static void test_oversized_head_refused_before_buffering(void)
{
    rig r;
    /* status 200, headers_len 0xffff: the parser must refuse at the fixed part */
    static const uint8_t bad[] = {0x00, 0xc8, 0xff, 0xff, 'X'};

    rig_init(&r, 256u);
    connect_and_send(&r, BL_HTTP_GET, NULL, 0u);
    host_respond(&r, bad, sizeof(bad), 2u);        /* the head is refused at its fourth byte, with the stream still open */
    pump(&r, 64u);
    assert(r.heads == 0 && r.ended == 0 && r.hrx.failed == BL_ERROR_LIMIT_EXCEEDED);
    assert(r.last_end.type == BL_ACT_SESSION_RESET && r.last_end.reset_reason == BORROWLINK_RESET_LIMIT_EXCEEDED);
}

/* A response that ends the stream while it is being refused: both directions are closed, so the session ends
 * normally and the reducer has nothing left to RESET.  The exchange failed all the same: the parser says so. */
static void test_a_refused_final_frame_is_visible_in_the_parser(void)
{
    rig r;
    static const uint8_t bad[] = {0x00, 0xc8, 0xff, 0xff, 'X'};

    rig_init(&r, 256u);
    connect_and_send(&r, BL_HTTP_GET, NULL, 0u);
    host_respond(&r, bad, sizeof(bad), 32u);
    pump(&r, 64u);
    assert(r.heads == 0 && r.ended == 0 && r.hrx.failed == BL_ERROR_LIMIT_EXCEEDED);
}

static void test_truncated_head_is_a_protocol_error(void)
{
    rig r;

    rig_init(&r, 256u);
    connect_and_send(&r, BL_HTTP_GET, NULL, 0u);
    host_respond(&r, G_RESPONSE_HEAD, 10u, 32u);     /* the stream ends inside the head */
    pump(&r, 64u);
    assert(r.heads == 0 && r.ended == 0 && r.hrx.failed == BL_ERROR_MALFORMED);
}

static void test_malformed_head_is_a_protocol_error(void)
{
    rig r;
    static const uint8_t bad[] = {0x00, 0x2a, 0x00, 0x00};   /* status 42 */

    rig_init(&r, 256u);
    connect_and_send(&r, BL_HTTP_GET, NULL, 0u);
    host_respond(&r, bad, sizeof(bad), 32u);
    pump(&r, 64u);
    assert(r.heads == 0 && r.ended == 0 && r.hrx.failed == BL_ERROR_MALFORMED);
}

static void test_peer_reset_reasons_reach_the_adapter(void)
{
    static const uint8_t reasons[] = {BORROWLINK_RESET_NO_NETWORK, BORROWLINK_RESET_UPSTREAM_FAILED,
                                      BORROWLINK_RESET_UPSTREAM_TIMEOUT, BORROWLINK_RESET_REJECTED,
                                      BORROWLINK_RESET_BUSY, BORROWLINK_RESET_LIMIT_EXCEEDED,
                                      BORROWLINK_RESET_SECURITY_ERROR};
    size_t i;

    for (i = 0u; i < sizeof(reasons); ++i) {
        rig r;
        uint8_t reason = reasons[i];

        rig_init(&r, 256u);
        connect_and_send(&r, BL_HTTP_GET, NULL, 0u);
        fh_send(&r.host, BL_CHANNEL_CONTROL, BORROWLINK_OPCODE_RESET, &reason, 1u);
        pump(&r, 64u);
        assert(r.ends == 1 && r.last_end.type == BL_ACT_SESSION_RESET);
        assert(r.last_end.local == 0u && r.last_end.reset_reason == reason);
        assert(r.heads == 0 && r.ended == 0);
    }
}

static void test_status_4xx_is_a_response_not_a_failure(void)
{
    rig r;
    static const uint8_t resp[] = {0x01, 0x94, 0x00, 0x00, 'n', 'o'};   /* 404, "no" */

    rig_init(&r, 256u);
    connect_and_send(&r, BL_HTTP_GET, NULL, 0u);
    host_respond(&r, resp, sizeof(resp), 4u);
    pump(&r, 64u);
    assert(r.status == 404 && r.body_len == 2u && r.ended == 1);
    assert(r.last_end.type != BL_ACT_SESSION_RESET);
}

/* PROTOCOL.md 9.2: the four frames of a whole GET exchange, byte for byte (the same bytes as the Python side's test). */
static const uint8_t F_HELLO[] = {0x00, 0x00, 0x10, 0x01, 0x01, 0x00, 0x12, 0x34, 0x01, 0x02, 0x03, 0x04,
                                  0x05, 0x06, 0x07, 0x08, 0x02, 0x00};
static const uint8_t F_ACCEPT[] = {0x00, 0x00, 0x11, 0x01, 0x00, 0x12, 0x34, 0x11, 0x12, 0x13, 0x14, 0x15,
                                   0x16, 0x17, 0x18, 0x02, 0x00};
static const uint8_t G_RESPONSE_OK[] = {
    0x00, 0xc8, 0x00, 0x18,
    0x43, 0x6f, 0x6e, 0x74, 0x65, 0x6e, 0x74, 0x2d, 0x54, 0x79, 0x70, 0x65,
    0x3a, 0x20, 0x74, 0x65, 0x78, 0x74, 0x2f, 0x70, 0x6c, 0x61, 0x69, 0x6e, 0x6f, 0x6b
};

static void test_golden_exchange(void)
{
    rig r;

    rig_init2(&r, 256u, 512u, 512u);
    assert(bl_driver_start(&r.drv, 0x1234u, 100u) == BL_OK);
    assert(r.host.frame_count == 1u);
    assert(r.host.frames[0].opcode == 0x10u && r.host.frames[0].channel == BL_CHANNEL_CONTROL);
    {
        uint8_t f[32];
        bl_frame_view v;
        size_t w = 0u;

        assert(bl_frame_encode(f, sizeof(f), &w, r.host.frames[0].seq, r.host.frames[0].opcode,
                               r.host.frames[0].payload, r.host.frames[0].payload_size) == BL_OK);
        assert(w == sizeof(F_HELLO) && memcmp(f, F_HELLO, w) == 0);
        assert(bl_frame_decode(&v, F_ACCEPT, sizeof(F_ACCEPT)) == BL_OK && v.opcode == 0x11u);
    }
    /* the host's ACCEPT, as a stream record (channel, length, frame), is F_ACCEPT */
    assert(r.host.out_len == 3u + sizeof(F_ACCEPT) && r.host.out[0] == BL_CHANNEL_CONTROL);
    assert(memcmp(r.host.out + 3, F_ACCEPT, sizeof(F_ACCEPT)) == 0);
    pump(&r, 64u);
    assert(r.opened == 1);
    assert(bl_http_client_send(&r.drv, BL_HTTP_GET, URL, strlen(URL), HDR, strlen(HDR), NULL, 0u, &r.lim,
                               r.scratch, sizeof(r.scratch)) == BL_OK);
    assert(r.host.frame_count == 2u);
    assert(r.host.frames[1].seq == 1u && r.host.frames[1].opcode == 0x03u && r.host.frames[1].channel == BL_CHANNEL_RELIABLE);
    assert(r.host.frames[1].payload_size == sizeof(G_REQUEST) && memcmp(r.host.frames[1].payload, G_REQUEST, sizeof(G_REQUEST)) == 0);
    fh_queue_frame(&r.host, BL_CHANNEL_RELIABLE, 1u, 0x03u, G_RESPONSE_OK, sizeof(G_RESPONSE_OK));
    pump(&r, 64u);
    assert(r.status == 200 && r.body_len == 2u && memcmp(r.body, "ok", 2u) == 0 && r.ended == 1);
}

/* ------------------------------------- the app gives up on the link in a hook */

static void fresh_parser(rig *r)
{
    assert(bl_http_rx_init(&r->hrx, 0, r->head, sizeof(r->head), &r->lim) == BL_OK);
    r->heads = 0;
    r->body_len = 0u;
    r->ended = 0;
}

static void lose_the_link(rig *r)
{
    assert(bl_driver_link_lost(&r->drv) == BL_OK);
}

static void start_on_a_new_link(rig *r)
{
    fh_init(&r->host, 48u);
    assert(bl_driver_start(&r->drv, 0x4343u, 900u) == BL_OK);
}

static void replace_the_link(rig *r)
{
    lose_the_link(r);
    fresh_parser(r);
    start_on_a_new_link(r);
}

static void replace_the_link_and_open(rig *r)
{
    replace_the_link(r);
    pump(r, 64u);
    assert(r->opened == 2);
}

/* 503 and "old body" in one frame: the app has seen enough at the head. */
static void drop_link_at_the_head(rig *r, void (*in_event)(rig *r), void (*in_end)(rig *r))
{
    static const uint8_t resp[] = {0x01, 0xf7, 0x00, 0x00, 'o', 'l', 'd', ' ', 'b', 'o', 'd', 'y'};

    rig_init(r, 256u);
    connect_and_send(r, BL_HTTP_GET, NULL, 0u);
    r->in_event = in_event;
    r->in_end = in_end;
    host_respond(r, resp, sizeof(resp), 32u);
    pump(r, 64u);
    assert(r->ends == 1);
}

static void next_exchange_works(rig *r)
{
    static const uint8_t resp[] = {0x00, 0xc8, 0x00, 0x00, 'n', 'e', 'w'};

    pump(r, 64u);
    assert(r->opened == 2 && r->heads == 0 && r->hrx.failed == 0);
    assert(bl_http_client_send(&r->drv, BL_HTTP_GET, URL, strlen(URL), HDR, strlen(HDR), NULL, 0u, &r->lim,
                               r->scratch, sizeof(r->scratch)) == BL_OK);
    host_respond(r, resp, sizeof(resp), 3u);
    pump(r, 64u);
    assert(r->status == 200 && r->body_len == 3u && memcmp(r->body, "new", 3u) == 0);
    assert(r->ended == 1 && r->hrx.failed == 0 && r->ends == 2);
    assert(r->host.protocol_errors == 0);
}

static void test_nothing_of_a_response_comes_after_its_link_is_gone(void)
{
    rig r;

    drop_link_at_the_head(&r, lose_the_link, NULL);
    assert(r.heads == 1 && r.status == 503 && r.body_len == 0u && r.ended == 0);

    /* the parser made ready for the next response does not get the old one's rest */
    drop_link_at_the_head(&r, replace_the_link, NULL);
    next_exchange_works(&r);

    /* the same, made ready in on_end and used later */
    drop_link_at_the_head(&r, lose_the_link, fresh_parser);
    start_on_a_new_link(&r);
    next_exchange_works(&r);
}

/* The head went out on a link that is gone; its body is not a request. */
static void test_a_body_does_not_follow_its_head_to_a_new_link(void)
{
    static const uint8_t body[] = {'B', 'O', 'D', 'Y'};
    rig r;

    rig_init(&r, 256u);
    assert(bl_driver_start(&r.drv, 0x4242u, 100u) == BL_OK);
    pump(&r, 64u);
    r.in_send = replace_the_link_and_open;
    assert(bl_http_client_send(&r.drv, BL_HTTP_POST, URL, strlen(URL), HDR, strlen(HDR), body, sizeof(body),
                               &r.lim, r.scratch, sizeof(r.scratch)) == BL_ERROR_STATE);
    assert(r.host.frame_count == 1u);       /* the new HELLO, nothing else */
    r.ends = 1;
    next_exchange_works(&r);
}

int main(void)
{
    test_golden_exchange();
    test_get_all_fragmentations();
    test_empty_body_response();
    test_post_streams_head_then_body();
    test_request_limits_send_nothing();
    test_response_body_over_limit_is_reset();
    test_oversized_head_refused_before_buffering();
    test_a_refused_final_frame_is_visible_in_the_parser();
    test_truncated_head_is_a_protocol_error();
    test_malformed_head_is_a_protocol_error();
    test_peer_reset_reasons_reach_the_adapter();
    test_status_4xx_is_a_response_not_a_failure();
    test_nothing_of_a_response_comes_after_its_link_is_gone();
    test_a_body_does_not_follow_its_head_to_a_new_link();
    return 0;
}
