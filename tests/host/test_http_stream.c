/*
 * HTTP profile streaming receive (bl_http_rx): the head once, the body in
 * slices, the end; the limits before anything is buffered.  Both directions, in
 * every cut of the stream.
 */
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <borrowlink/http.h>

#define URL "http://example.com/a"
#define HDR "Accept: */*"

static const bl_http_limits LIM = {64u, 128u, 64u};

typedef struct {
    int heads, bodies, ends;
    uint8_t body[256];
    size_t body_len;
    bl_http_request_view req;
    bl_http_response_view res;
    char text[160];          /* url + headers, copied: the views die with the next feed */
} seen;

/* Feeds `stream` to the parser cut into `piece` byte slices; end_stream goes with the last slice. */
static bl_result run(bl_http_rx *rx, const uint8_t *stream, size_t n, size_t piece, seen *s)
{
    size_t pos = 0u;
    int more = 1;

    memset(s, 0, sizeof(*s));
    while (more) {
        size_t take = n - pos < piece ? n - pos : piece;
        int last = pos + take == n;
        size_t off = 0u;
        bl_http_event ev;

        for (;;) {
            size_t used = 0u;
            bl_result r = bl_http_rx_feed(rx, stream + pos + off, take - off, last, &used, &ev);

            if (r != BL_OK) {
                return r;
            }
            off += used;
            if (ev.kind == BL_HTTP_EV_HEAD) {
                s->heads++;
                if (rx->is_request) {
                    s->req = ev.request;
                    assert(ev.request.body_len == 0u);
                    memcpy(s->text, ev.request.url, ev.request.url_len);
                    memcpy(s->text + ev.request.url_len, ev.request.headers, ev.request.headers_len);
                } else {
                    s->res = ev.response;
                    assert(ev.response.body_len == 0u);
                    memcpy(s->text, ev.response.headers, ev.response.headers_len);
                }
            } else if (ev.kind == BL_HTTP_EV_BODY) {
                assert(s->heads == 1);
                assert(s->body_len + ev.size <= sizeof(s->body));
                memcpy(s->body + s->body_len, ev.data, ev.size);
                s->body_len += ev.size;
                s->bodies++;
            } else if (ev.kind == BL_HTTP_EV_END) {
                s->ends++;
                return BL_OK;
            } else {
                break;
            }
        }
        pos += take;
        more = !last;
        if (take == 0u) {
            more = 0;
        }
    }
    return BL_OK;
}

static size_t make_request(uint8_t *out, size_t cap, uint8_t method, const char *body)
{
    size_t len = 0u;

    assert(bl_http_encode_request(out, cap, &len, method, URL, strlen(URL), HDR, strlen(HDR), &LIM) == BL_OK);
    memcpy(out + len, body, strlen(body));
    return len + strlen(body);
}

static void test_request_every_cut(void)
{
    uint8_t stream[160];
    size_t n = make_request(stream, sizeof(stream), BL_HTTP_POST, "0123456789");
    size_t piece;

    for (piece = 1u; piece <= n + 1u; ++piece) {
        uint8_t head[256];
        bl_http_rx rx;
        seen s;

        assert(bl_http_rx_init(&rx, 1, head, sizeof(head), &LIM) == BL_OK);
        assert(run(&rx, stream, n, piece, &s) == BL_OK);
        assert(s.heads == 1 && s.ends == 1);
        assert(s.req.method == BL_HTTP_POST);
        assert(s.req.url_len == strlen(URL) && memcmp(s.text, URL, s.req.url_len) == 0);
        assert(s.req.headers_len == strlen(HDR) && memcmp(s.text + s.req.url_len, HDR, s.req.headers_len) == 0);
        assert(s.body_len == 10u && memcmp(s.body, "0123456789", 10u) == 0);
    }
}

static void test_response_every_cut(void)
{
    uint8_t stream[160];
    size_t len = 0u;
    size_t piece;

    assert(bl_http_encode_response(stream, sizeof(stream), &len, 200u, "Content-Type: text/plain", 24u) == BL_OK);
    memcpy(stream + len, "body!", 5u);
    len += 5u;
    for (piece = 1u; piece <= len + 1u; ++piece) {
        uint8_t head[256];
        bl_http_rx rx;
        seen s;

        assert(bl_http_rx_init(&rx, 0, head, sizeof(head), &LIM) == BL_OK);
        assert(run(&rx, stream, len, piece, &s) == BL_OK);
        assert(s.heads == 1 && s.ends == 1 && s.res.status == 200u);
        assert(s.res.headers_len == 24u && memcmp(s.text, "Content-Type: text/plain", 24u) == 0);
        assert(s.body_len == 5u && memcmp(s.body, "body!", 5u) == 0);
    }
}

static void test_no_body(void)
{
    uint8_t stream[64], head[256];
    size_t n = make_request(stream, sizeof(stream), BL_HTTP_GET, "");
    bl_http_rx rx;
    seen s;

    assert(bl_http_rx_init(&rx, 1, head, sizeof(head), &LIM) == BL_OK);
    assert(run(&rx, stream, n, n, &s) == BL_OK);
    assert(s.heads == 1 && s.bodies == 0 && s.ends == 1);
}

static void test_body_limit(void)
{
    uint8_t stream[160], head[256];
    size_t n = make_request(stream, sizeof(stream), BL_HTTP_PUT, "");
    bl_http_rx rx;
    seen s;
    uint8_t big[65];

    /* exactly at the limit is fine; one more byte is LIMIT_EXCEEDED, wherever the cut falls */
    memset(big, 'b', sizeof(big));
    memcpy(stream + n, big, 64u);
    assert(bl_http_rx_init(&rx, 1, head, sizeof(head), &LIM) == BL_OK);
    assert(run(&rx, stream, n + 64u, 7u, &s) == BL_OK && s.body_len == 64u && s.ends == 1);
    memcpy(stream + n, big, 65u);
    assert(bl_http_rx_init(&rx, 1, head, sizeof(head), &LIM) == BL_OK);
    assert(run(&rx, stream, n + 65u, 7u, &s) == BL_ERROR_LIMIT_EXCEEDED);
    assert(s.body_len <= 64u);
    /* sticky */
    {
        size_t used = 0u;
        bl_http_event ev;

        assert(bl_http_rx_feed(&rx, big, 1u, 0, &used, &ev) == BL_ERROR_STATE);
    }
}

static void test_oversized_fields_refused_at_the_fixed_part(void)
{
    uint8_t head[256];
    bl_http_rx rx;
    bl_http_event ev;
    size_t used = 0u;
    static const uint8_t req_url[] = {0x01, 0x00, 0x41, 0x00, 0x00};       /* url_len 65 > 64 */
    static const uint8_t req_hdr[] = {0x01, 0x00, 0x05, 0x00, 0x81};       /* headers_len 129 > 128 */
    static const uint8_t res_hdr[] = {0x00, 0xc8, 0x00, 0x81};

    assert(bl_http_rx_init(&rx, 1, head, sizeof(head), &LIM) == BL_OK);
    assert(bl_http_rx_feed(&rx, req_url, sizeof(req_url), 0, &used, &ev) == BL_ERROR_LIMIT_EXCEEDED);
    assert(bl_http_rx_init(&rx, 1, head, sizeof(head), &LIM) == BL_OK);
    assert(bl_http_rx_feed(&rx, req_hdr, sizeof(req_hdr), 0, &used, &ev) == BL_ERROR_LIMIT_EXCEEDED);
    assert(bl_http_rx_init(&rx, 0, head, sizeof(head), &LIM) == BL_OK);
    assert(bl_http_rx_feed(&rx, res_hdr, sizeof(res_hdr), 0, &used, &ev) == BL_ERROR_LIMIT_EXCEEDED);
}

static void test_malformed_heads(void)
{
    uint8_t head[256];
    bl_http_rx rx;
    seen s;
    static const uint8_t bad_method[] = {0x09, 0x00, 0x01, 0x00, 0x00, 'a'};
    static const uint8_t empty_url[] = {0x01, 0x00, 0x00, 0x00, 0x00};
    static const uint8_t bad_status[] = {0x00, 0x63, 0x00, 0x00};
    static const uint8_t nul_header[] = {0x00, 0xc8, 0x00, 0x03, 'A', ':', 0x00};

    assert(bl_http_rx_init(&rx, 1, head, sizeof(head), &LIM) == BL_OK);
    assert(run(&rx, bad_method, sizeof(bad_method), 3u, &s) == BL_ERROR_MALFORMED);
    assert(bl_http_rx_init(&rx, 1, head, sizeof(head), &LIM) == BL_OK);
    assert(run(&rx, empty_url, sizeof(empty_url), 5u, &s) == BL_ERROR_MALFORMED);
    assert(bl_http_rx_init(&rx, 0, head, sizeof(head), &LIM) == BL_OK);
    assert(run(&rx, bad_status, sizeof(bad_status), 4u, &s) == BL_ERROR_MALFORMED);
    assert(bl_http_rx_init(&rx, 0, head, sizeof(head), &LIM) == BL_OK);
    assert(run(&rx, nul_header, sizeof(nul_header), 2u, &s) == BL_ERROR_MALFORMED);
}

static void test_stream_ending_inside_the_head(void)
{
    uint8_t stream[64], head[256];
    size_t n = make_request(stream, sizeof(stream), BL_HTTP_GET, "");
    size_t cut;

    for (cut = 0u; cut < n; ++cut) {
        bl_http_rx rx;
        seen s;

        assert(bl_http_rx_init(&rx, 1, head, sizeof(head), &LIM) == BL_OK);
        assert(run(&rx, stream, cut, cut == 0u ? 1u : cut, &s) == BL_ERROR_MALFORMED);
    }
}

/* An empty DATA frame has no payload to point at. */
static void test_no_bytes_and_no_pointer(void)
{
    uint8_t stream[64], head[256];
    size_t n = make_request(stream, sizeof(stream), BL_HTTP_POST, "abc");
    size_t cut;

    for (cut = 0u; cut <= n; ++cut) {
        bl_http_rx rx;
        bl_http_event ev;
        size_t off = 0u, used = 0u;

        assert(bl_http_rx_init(&rx, 1, head, sizeof(head), &LIM) == BL_OK);
        while (off < cut) {
            assert(bl_http_rx_feed(&rx, stream + off, cut - off, 0, &used, &ev) == BL_OK);
            off += used;
        }
        assert(bl_http_rx_feed(&rx, NULL, 0u, 0, &used, &ev) == BL_OK);
        assert(used == 0u && ev.kind == BL_HTTP_EV_NONE);
    }
}

static void test_state_after_the_end(void)
{
    uint8_t stream[64], head[256];
    size_t n = make_request(stream, sizeof(stream), BL_HTTP_GET, "");
    bl_http_rx rx;
    bl_http_event ev;
    size_t used = 0u;
    seen s;

    assert(bl_http_rx_init(&rx, 1, head, sizeof(head), &LIM) == BL_OK);
    assert(run(&rx, stream, n, n, &s) == BL_OK && s.ends == 1);
    assert(bl_http_rx_feed(&rx, stream, 1u, 1, &used, &ev) == BL_ERROR_STATE);
}

static void test_init_and_arguments(void)
{
    uint8_t head[256];
    bl_http_rx rx;
    bl_http_event ev;
    size_t used = 0u;

    /* 5 + 64 + 128 = 197 bytes are needed for a request, 4 + 128 for a response */
    assert(bl_http_rx_init(&rx, 1, head, 196u, &LIM) == BL_ERROR_BUFFER_TOO_SMALL);
    assert(bl_http_rx_init(&rx, 1, head, 197u, &LIM) == BL_OK);
    assert(bl_http_rx_init(&rx, 0, head, 131u, &LIM) == BL_ERROR_BUFFER_TOO_SMALL);
    assert(bl_http_rx_init(&rx, 0, head, 132u, &LIM) == BL_OK);
    assert(bl_http_rx_init(NULL, 1, head, sizeof(head), &LIM) == BL_ERROR_ARGUMENT);
    assert(bl_http_rx_init(&rx, 1, NULL, sizeof(head), &LIM) == BL_ERROR_ARGUMENT);
    assert(bl_http_rx_init(&rx, 1, head, sizeof(head), NULL) == BL_ERROR_ARGUMENT);
    assert(bl_http_rx_init(&rx, 1, head, sizeof(head), &LIM) == BL_OK);
    assert(bl_http_rx_feed(NULL, head, 1u, 0, &used, &ev) == BL_ERROR_ARGUMENT);
    assert(bl_http_rx_feed(&rx, head, 1u, 0, NULL, &ev) == BL_ERROR_ARGUMENT);
    assert(bl_http_rx_feed(&rx, head, 1u, 0, &used, NULL) == BL_ERROR_ARGUMENT);
    assert(bl_http_rx_feed(&rx, NULL, 1u, 0, &used, &ev) == BL_ERROR_ARGUMENT);
}

static void test_corruption_is_safe(void)
{
    uint8_t good[160], bytes[160], head[256];
    size_t n = make_request(good, sizeof(good), BL_HTTP_POST, "payload");
    uint32_t state = 12345u;
    size_t trial;

    for (trial = 0u; trial < 2000u; ++trial) {
        bl_http_rx rx;
        seen s;
        size_t i, flips = 1u + trial % 4u;

        memcpy(bytes, good, n);
        for (i = 0u; i < flips; ++i) {
            state = state * 1664525u + 1013904223u;
            bytes[(state >> 8) % n] ^= (uint8_t)(1u << ((state >> 4) % 8u));
        }
        assert(bl_http_rx_init(&rx, 1, head, sizeof(head), &LIM) == BL_OK);
        (void)run(&rx, bytes, n, 1u + trial % 9u, &s);   /* any result is fine; it must not misbehave under ASan/UBSan */
    }
}

int main(void)
{
    test_request_every_cut();
    test_response_every_cut();
    test_no_body();
    test_body_limit();
    test_oversized_fields_refused_at_the_fixed_part();
    test_malformed_heads();
    test_stream_ending_inside_the_head();
    test_no_bytes_and_no_pointer();
    test_state_after_the_end();
    test_init_and_arguments();
    test_corruption_is_safe();
    return 0;
}
