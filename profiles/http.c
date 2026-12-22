#include <borrowlink/http.h>

#include <string.h>

static uint16_t bl_get_u16(const uint8_t *in)
{
    return (uint16_t)(((uint16_t)in[0] << 8) | in[1]);
}

static void bl_put_u16(uint8_t *out, uint16_t v)
{
    out[0] = (uint8_t)(v >> 8);
    out[1] = (uint8_t)v;
}

static int bl_http_method_valid(uint8_t method)
{
    return method >= (uint8_t)BL_HTTP_GET && method <= (uint8_t)BL_HTTP_OPTIONS;
}

/* Responses: 1xx..5xx.  4xx and 5xx are ordinary responses (section 9). */
static int bl_http_status_valid(uint16_t status)
{
    return status >= 100u && status <= 599u;
}

static int bl_http_is_cont(const uint8_t *s, size_t i, size_t n, uint8_t lo,
                           uint8_t hi)
{
    return i < n && s[i] >= lo && s[i] <= hi;
}

/* Strict UTF-8 (RFC 3629): no overlong forms, no surrogates, max U+10FFFF. */
static int bl_http_utf8_valid(const uint8_t *s, size_t n)
{
    size_t i = 0u;

    while (i < n) {
        uint8_t c = s[i];

        if (c < 0x80u) {
            i += 1u;
        } else if (c >= 0xc2u && c <= 0xdfu) {
            if (!bl_http_is_cont(s, i + 1u, n, 0x80u, 0xbfu)) {
                return 0;
            }
            i += 2u;
        } else if (c >= 0xe0u && c <= 0xefu) {
            uint8_t lo = (c == 0xe0u) ? 0xa0u : 0x80u;
            uint8_t hi = (c == 0xedu) ? 0x9fu : 0xbfu;

            if (!bl_http_is_cont(s, i + 1u, n, lo, hi) ||
                !bl_http_is_cont(s, i + 2u, n, 0x80u, 0xbfu)) {
                return 0;
            }
            i += 3u;
        } else if (c >= 0xf0u && c <= 0xf4u) {
            uint8_t lo = (c == 0xf0u) ? 0x90u : 0x80u;
            uint8_t hi = (c == 0xf4u) ? 0x8fu : 0xbfu;

            if (!bl_http_is_cont(s, i + 1u, n, lo, hi) ||
                !bl_http_is_cont(s, i + 2u, n, 0x80u, 0xbfu) ||
                !bl_http_is_cont(s, i + 3u, n, 0x80u, 0xbfu)) {
                return 0;
            }
            i += 4u;
        } else {
            return 0;
        }
    }
    return 1;
}

/* url: non-empty UTF-8 without C0 controls (NUL, CR, LF, ...) and DEL, so it
 * cannot smuggle a line break into the request line the Host builds. */
static int bl_http_url_valid(const uint8_t *s, size_t n)
{
    size_t i;

    if (n == 0u) {
        return 0;
    }
    for (i = 0u; i < n; ++i) {
        if (s[i] < 0x20u || s[i] == 0x7fu) {
            return 0;
        }
    }
    return bl_http_utf8_valid(s, n);
}

static int bl_http_is_token_char(uint8_t c)
{
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9')) {
        return 1;
    }
    switch (c) {
    case '!': case '#': case '$': case '%': case '&': case '\'': case '*':
    case '+': case '-': case '.': case '^': case '_': case '`': case '|':
    case '~':
        return 1;
    default:
        return 0;
    }
}

/* headers: "Name: value" lines separated by CRLF, an optional CRLF after the
 * last one.  CR and LF are legal only as that separator; NUL never; an empty
 * line (which would end the header block) is refused. */
static int bl_http_headers_valid(const uint8_t *s, size_t n)
{
    size_t pos = 0u;

    if (n == 0u) {
        return 1;
    }
    if (!bl_http_utf8_valid(s, n)) {
        return 0;
    }
    while (pos < n) {
        size_t i = pos;
        size_t name_end = 0u;

        while (i < n && s[i] != '\r' && s[i] != '\n') {
            if (s[i] == 0u) {
                return 0;
            }
            if (name_end == 0u && s[i] == ':') {
                name_end = i;
            }
            i += 1u;
        }
        /* a name of at least one token character, then ':' */
        if (name_end == 0u || name_end == pos) {
            return 0;
        }
        for (size_t k = pos; k < name_end; ++k) {
            if (!bl_http_is_token_char(s[k])) {
                return 0;
            }
        }
        if (i == n) {
            return 1;
        }
        /* s[i] is CR or LF: only CRLF is allowed */
        if (s[i] != '\r' || i + 1u >= n || s[i + 1u] != '\n') {
            return 0;
        }
        pos = i + 2u;
    }
    return 1;
}

static bl_result bl_http_fields_fit(size_t url_len, size_t headers_len,
                                    const bl_http_limits *lim)
{
    if (url_len > lim->max_url || url_len > BORROWLINK_HTTP_FIELD_MAX ||
        headers_len > lim->max_headers ||
        headers_len > BORROWLINK_HTTP_FIELD_MAX) {
        return BL_ERROR_LIMIT_EXCEEDED;
    }
    return BL_OK;
}

bl_result bl_http_encode_request(uint8_t *out, size_t cap, size_t *len,
                                 uint8_t method, const char *url,
                                 size_t url_len, const char *headers,
                                 size_t headers_len, const bl_http_limits *lim)
{
    size_t size;
    bl_result result;

    if (len != NULL) {
        *len = 0u;
    }
    if (out == NULL || len == NULL || lim == NULL ||
        (url == NULL && url_len != 0u) ||
        (headers == NULL && headers_len != 0u)) {
        return BL_ERROR_ARGUMENT;
    }
    if (!bl_http_method_valid(method)) {
        return BL_ERROR_MALFORMED;
    }
    result = bl_http_fields_fit(url_len, headers_len, lim);
    if (result != BL_OK) {
        return result;
    }
    if (!bl_http_url_valid((const uint8_t *)url, url_len) ||
        !bl_http_headers_valid((const uint8_t *)headers, headers_len)) {
        return BL_ERROR_MALFORMED;
    }
    size = BORROWLINK_HTTP_REQUEST_FIXED_SIZE + url_len + headers_len;
    if (cap < size) {
        return BL_ERROR_BUFFER_TOO_SMALL;
    }
    out[0] = method;
    bl_put_u16(out + 1, (uint16_t)url_len);
    bl_put_u16(out + 3, (uint16_t)headers_len);
    memcpy(out + BORROWLINK_HTTP_REQUEST_FIXED_SIZE, url, url_len);
    if (headers_len != 0u) {
        memcpy(out + BORROWLINK_HTTP_REQUEST_FIXED_SIZE + url_len, headers,
               headers_len);
    }
    *len = size;
    return BL_OK;
}

bl_result bl_http_request_head_size(const uint8_t *in, size_t n, size_t *head,
                                    const bl_http_limits *lim)
{
    size_t url_len;
    size_t headers_len;
    bl_result result;

    if (in == NULL || head == NULL || lim == NULL) {
        return BL_ERROR_ARGUMENT;
    }
    if (n < BORROWLINK_HTTP_REQUEST_FIXED_SIZE || !bl_http_method_valid(in[0])) {
        return BL_ERROR_MALFORMED;
    }
    url_len = bl_get_u16(in + 1);
    headers_len = bl_get_u16(in + 3);
    result = bl_http_fields_fit(url_len, headers_len, lim);
    if (result != BL_OK) {
        return result;
    }
    *head = BORROWLINK_HTTP_REQUEST_FIXED_SIZE + url_len + headers_len;
    return BL_OK;
}

bl_result bl_http_decode_request(const uint8_t *in, size_t n,
                                 bl_http_request_view *out,
                                 const bl_http_limits *lim)
{
    bl_http_request_view view;
    size_t head;
    bl_result result;

    if (in == NULL || out == NULL || lim == NULL) {
        return BL_ERROR_ARGUMENT;
    }
    result = bl_http_request_head_size(in, n, &head, lim);
    if (result != BL_OK) {
        return result;
    }
    if (n < head) {
        return BL_ERROR_MALFORMED;
    }
    view.method = in[0];
    view.url_len = bl_get_u16(in + 1);
    view.headers_len = bl_get_u16(in + 3);
    view.url = (const char *)(in + BORROWLINK_HTTP_REQUEST_FIXED_SIZE);
    view.headers = view.url + view.url_len;
    view.body = in + head;
    view.body_len = n - head;
    if (view.body_len > lim->max_body) {
        return BL_ERROR_LIMIT_EXCEEDED;
    }
    if (!bl_http_url_valid((const uint8_t *)view.url, view.url_len) ||
        !bl_http_headers_valid((const uint8_t *)view.headers,
                               view.headers_len)) {
        return BL_ERROR_MALFORMED;
    }
    *out = view;
    return BL_OK;
}

bl_result bl_http_encode_response(uint8_t *out, size_t cap, size_t *len,
                                  uint16_t status, const char *headers,
                                  size_t headers_len)
{
    size_t size;

    if (len != NULL) {
        *len = 0u;
    }
    if (out == NULL || len == NULL || (headers == NULL && headers_len != 0u)) {
        return BL_ERROR_ARGUMENT;
    }
    if (!bl_http_status_valid(status)) {
        return BL_ERROR_MALFORMED;
    }
    if (headers_len > BORROWLINK_HTTP_FIELD_MAX) {
        return BL_ERROR_LIMIT_EXCEEDED;
    }
    if (!bl_http_headers_valid((const uint8_t *)headers, headers_len)) {
        return BL_ERROR_MALFORMED;
    }
    size = BORROWLINK_HTTP_RESPONSE_FIXED_SIZE + headers_len;
    if (cap < size) {
        return BL_ERROR_BUFFER_TOO_SMALL;
    }
    bl_put_u16(out, status);
    bl_put_u16(out + 2, (uint16_t)headers_len);
    if (headers_len != 0u) {
        memcpy(out + BORROWLINK_HTTP_RESPONSE_FIXED_SIZE, headers, headers_len);
    }
    *len = size;
    return BL_OK;
}

bl_result bl_http_response_head_size(const uint8_t *in, size_t n, size_t *head,
                                     const bl_http_limits *lim)
{
    size_t headers_len;

    if (in == NULL || head == NULL || lim == NULL) {
        return BL_ERROR_ARGUMENT;
    }
    if (n < BORROWLINK_HTTP_RESPONSE_FIXED_SIZE ||
        !bl_http_status_valid(bl_get_u16(in))) {
        return BL_ERROR_MALFORMED;
    }
    headers_len = bl_get_u16(in + 2);
    if (headers_len > lim->max_headers) {
        return BL_ERROR_LIMIT_EXCEEDED;
    }
    *head = BORROWLINK_HTTP_RESPONSE_FIXED_SIZE + headers_len;
    return BL_OK;
}

bl_result bl_http_decode_response(const uint8_t *in, size_t n,
                                  bl_http_response_view *out,
                                  const bl_http_limits *lim)
{
    bl_http_response_view view;
    size_t head;
    bl_result result;

    if (in == NULL || out == NULL || lim == NULL) {
        return BL_ERROR_ARGUMENT;
    }
    result = bl_http_response_head_size(in, n, &head, lim);
    if (result != BL_OK) {
        return result;
    }
    if (n < head) {
        return BL_ERROR_MALFORMED;
    }
    view.status = bl_get_u16(in);
    view.headers_len = bl_get_u16(in + 2);
    view.headers = (const char *)(in + BORROWLINK_HTTP_RESPONSE_FIXED_SIZE);
    view.body = in + head;
    view.body_len = n - head;
    if (view.body_len > lim->max_body) {
        return BL_ERROR_LIMIT_EXCEEDED;
    }
    if (!bl_http_headers_valid((const uint8_t *)view.headers,
                               view.headers_len)) {
        return BL_ERROR_MALFORMED;
    }
    *out = view;
    return BL_OK;
}

bl_result bl_http_body_add(size_t *total, size_t chunk,
                           const bl_http_limits *lim)
{
    if (total == NULL || lim == NULL) {
        return BL_ERROR_ARGUMENT;
    }
    if (chunk > lim->max_body || *total > lim->max_body - chunk) {
        return BL_ERROR_LIMIT_EXCEEDED;
    }
    *total += chunk;
    return BL_OK;
}

/* ---- streaming receive ------------------------------------------------- */

bl_result bl_http_rx_init(bl_http_rx *rx, int is_request, uint8_t *head,
                          size_t head_cap, const bl_http_limits *lim)
{
    size_t largest;

    if (rx == NULL || head == NULL || lim == NULL) {
        return BL_ERROR_ARGUMENT;
    }
    /* the head is never larger than its 16-bit fields allow, whatever the limits say */
    largest = is_request
                  ? BORROWLINK_HTTP_REQUEST_FIXED_SIZE +
                        (lim->max_url < BORROWLINK_HTTP_FIELD_MAX ? lim->max_url : BORROWLINK_HTTP_FIELD_MAX) +
                        (lim->max_headers < BORROWLINK_HTTP_FIELD_MAX ? lim->max_headers : BORROWLINK_HTTP_FIELD_MAX)
                  : BORROWLINK_HTTP_RESPONSE_FIXED_SIZE +
                        (lim->max_headers < BORROWLINK_HTTP_FIELD_MAX ? lim->max_headers : BORROWLINK_HTTP_FIELD_MAX);
    if (head_cap < largest) {
        return BL_ERROR_BUFFER_TOO_SMALL;
    }
    memset(rx, 0, sizeof(*rx));
    rx->head = head;
    rx->head_cap = head_cap;
    rx->lim = *lim;
    rx->is_request = is_request ? 1u : 0u;
    return BL_OK;
}

static bl_result bl_http_rx_fail(bl_http_rx *rx, bl_result result)
{
    rx->failed = (uint8_t)result;
    return result;
}

/* Collects head bytes; returns once the head is complete, `input` is used up, or an error. */
static bl_result bl_http_rx_collect(bl_http_rx *rx, const uint8_t *input,
                                    size_t input_size, size_t *used)
{
    const size_t fixed = rx->is_request ? BORROWLINK_HTTP_REQUEST_FIXED_SIZE
                                        : BORROWLINK_HTTP_RESPONSE_FIXED_SIZE;
    size_t take;
    bl_result result;

    *used = 0u;
    if (input_size == 0u) {
        return BL_OK; /* `input` may be NULL */
    }
    if (rx->need == 0u) {
        take = fixed - rx->have;
        if (take > input_size) {
            take = input_size;
        }
        memcpy(rx->head + rx->have, input, take);
        rx->have += take;
        *used = take;
        if (rx->have < fixed) {
            return BL_OK;
        }
        /* the lengths are known: refuse an oversized head before buffering any of it */
        result = rx->is_request
                     ? bl_http_request_head_size(rx->head, rx->have, &rx->need, &rx->lim)
                     : bl_http_response_head_size(rx->head, rx->have, &rx->need, &rx->lim);
        if (result != BL_OK) {
            return result;
        }
        if (rx->need > rx->head_cap) {
            return BL_ERROR_LIMIT_EXCEEDED;
        }
    }
    take = rx->need - rx->have;
    if (take > input_size - *used) {
        take = input_size - *used;
    }
    memcpy(rx->head + rx->have, input + *used, take);
    rx->have += take;
    *used += take;
    return BL_OK;
}

bl_result bl_http_rx_feed(bl_http_rx *rx, const uint8_t *input,
                          size_t input_size, int end_stream, size_t *consumed,
                          bl_http_event *event)
{
    size_t used = 0u;
    bl_result result;

    if (consumed != NULL) {
        *consumed = 0u;
    }
    if (event != NULL) {
        memset(event, 0, sizeof(*event));
    }
    if (rx == NULL || consumed == NULL || event == NULL ||
        (input == NULL && input_size != 0u)) {
        return BL_ERROR_ARGUMENT;
    }
    if (rx->failed || rx->ended) {
        return BL_ERROR_STATE;
    }
    if (!rx->head_done) {
        result = bl_http_rx_collect(rx, input, input_size, &used);
        if (result != BL_OK) {
            return bl_http_rx_fail(rx, result);
        }
        *consumed = used;
        if (rx->need == 0u || rx->have < rx->need) {
            /* the head is not complete: only the end of the stream can still say something */
            if (used == input_size && end_stream) {
                return bl_http_rx_fail(rx, BL_ERROR_MALFORMED);
            }
            return BL_OK;               /* BL_HTTP_EV_NONE: need more bytes */
        }
        rx->head_done = 1u;
        event->kind = BL_HTTP_EV_HEAD;
        if (rx->is_request) {
            result = bl_http_decode_request(rx->head, rx->have, &event->request, &rx->lim);
        } else {
            result = bl_http_decode_response(rx->head, rx->have, &event->response, &rx->lim);
        }
        if (result != BL_OK) {
            event->kind = BL_HTTP_EV_NONE;
            return bl_http_rx_fail(rx, result);
        }
        return BL_OK;
    }
    if (input_size != 0u) {
        result = bl_http_body_add(&rx->body_total, input_size, &rx->lim);
        if (result != BL_OK) {
            return bl_http_rx_fail(rx, result);
        }
        *consumed = input_size;
        event->kind = BL_HTTP_EV_BODY;
        event->data = input;
        event->size = input_size;
        return BL_OK;
    }
    if (end_stream) {
        rx->ended = 1u;
        event->kind = BL_HTTP_EV_END;
    }
    return BL_OK;
}
