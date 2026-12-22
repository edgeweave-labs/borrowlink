/*
 * examples/linux-node against the scripted Host, over a loopback socket: what
 * the node does when the Host's messages come in an order, or in a size of
 * read, that its main loop did not ask for.  The node runs in this process, the
 * Host in a child.
 */
#define main node_main
#include "../../examples/linux-node/main.c"
#undef main

#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <fake_host.h>

typedef struct {
    int fd;
    fake_host h;
} peer;

/* Reads until the node has sent `n` messages. */
static void until_messages(peer *p, size_t n)
{
    while (fh_messages(&p->h, 0u, NULL, 0u, NULL) < n) {
        uint8_t buf[512];
        ssize_t got = recv(p->fd, buf, sizeof(buf), 0);

        assert(got > 0);
        fh_receive(&p->h, buf, (size_t)got);
        assert(p->h.protocol_errors == 0);
    }
}

/* Everything queued goes out in one write: the node reads it in one piece. */
static void flush(peer *p)
{
    assert(send(p->fd, p->h.out, p->h.out_len, MSG_NOSIGNAL) ==
           (ssize_t)p->h.out_len);
    p->h.out_len = 0u;
}

static void peer_open(peer *p, int listener)
{
    fh_init(&p->h, 512u);
    p->fd = accept(listener, NULL, NULL);
    assert(p->fd >= 0);
    while (p->h.out_len == 0u) {
        uint8_t buf[64];
        ssize_t got = recv(p->fd, buf, sizeof(buf), 0);

        assert(got > 0);
        fh_receive(&p->h, buf, (size_t)got);
    }
    flush(p);
}

static void queue_ack(peer *p, uint16_t id, uint8_t status)
{
    uint8_t b[BORROWLINK_MSG_HEADER_MAX];
    bl_msg_header h;
    size_t w = 0u;

    memset(&h, 0, sizeof(h));
    h.cmd = BORROWLINK_MSG_ACK;
    h.id = id;
    h.status = status;
    assert(bl_msg_header_encode(b, sizeof(b), &w, &h) == BL_OK);
    fh_send_message(&p->h, b, w, 64u);
}

static void queue_rpc(peer *p, uint16_t id)
{
    uint8_t b[128];
    bl_msg_header h;
    cbor_w c;
    size_t w = 0u;

    memset(&h, 0, sizeof(h));
    h.cmd = BORROWLINK_MSG_DELIVER;
    h.id = id;
    h.source_node_id = 0xaau;
    h.topic = TOPIC_RPC_REQUEST;
    assert(bl_msg_header_encode(b, sizeof(b), &w, &h) == BL_OK);
    cbor_w_init(&c, b + w, sizeof(b) - w);
    cbor_w_map(&c, 4u);
    cbor_w_text(&c, "id");
    cbor_w_uint(&c, id);
    cbor_w_text(&c, "cap");
    cbor_w_text(&c, "led");
    cbor_w_text(&c, "method");
    cbor_w_text(&c, "set");
    cbor_w_text(&c, "args");
    cbor_w_map(&c, 1u);
    cbor_w_text(&c, "on");
    cbor_w_bool(&c, 1);
    assert(!c.overflow);
    fh_send_message(&p->h, b, w + c.len, 20u);
}

/* The node's message `index` is a PUBLISH; returns its id. */
static uint16_t published(const peer *p, size_t index, uint16_t topic)
{
    uint8_t m[600];
    size_t n = 0u;

    (void)fh_messages(&p->h, index, m, sizeof(m), &n);
    assert(n > 5u && m[0] == BORROWLINK_MSG_PUBLISH);
    assert((((unsigned)m[3] << 8) | m[4]) == topic);
    return (uint16_t)(((unsigned)m[1] << 8) | m[2]);
}

static void acked(const peer *p, size_t index, uint16_t id, uint8_t status)
{
    uint8_t m[600];
    size_t n = 0u;

    (void)fh_messages(&p->h, index, m, sizeof(m), &n);
    assert(n == 4u && m[0] == BORROWLINK_MSG_ACK);
    assert((((unsigned)m[1] << 8) | m[2]) == id && m[3] == status);
}

/* The node closes its direction; the Host answers and leaves. */
static void peer_close(peer *p)
{
    while (p->h.frames[p->h.frame_count - 1u].opcode !=
           BORROWLINK_OPCODE_DATA_END_STREAM) {
        uint8_t buf[256];
        ssize_t got = recv(p->fd, buf, sizeof(buf), 0);

        assert(got > 0);
        fh_receive(&p->h, buf, (size_t)got);
    }
    assert(p->h.protocol_errors == 0);
    fh_send(&p->h, BL_CHANNEL_RELIABLE, BORROWLINK_OPCODE_DATA_END_STREAM, NULL,
            0u);
    flush(p);
}

/* ------------------------------------------------------------ the Hosts */

/* The call comes while the node waits for the ACK of its data point. */
static void host_calls_before_the_ack(peer *p)
{
    until_messages(p, 1u);
    queue_ack(p, published(p, 0u, TOPIC_MANIFEST), BORROWLINK_ACK_ACCEPTED);
    flush(p);
    until_messages(p, 2u);
    queue_rpc(p, 9u);
    queue_ack(p, published(p, 1u, TOPIC_TEMP_VALUE), BORROWLINK_ACK_ACCEPTED);
    flush(p);
    until_messages(p, 4u);
    acked(p, 2u, 9u, BORROWLINK_ACK_ACCEPTED);
    queue_ack(p, published(p, 3u, TOPIC_RPC_REPLY), BORROWLINK_ACK_ACCEPTED);
    flush(p);
    peer_close(p);
}

/* Two calls arrive in one read. */
static void host_calls_twice_at_once(peer *p)
{
    until_messages(p, 1u);
    queue_ack(p, published(p, 0u, TOPIC_MANIFEST), BORROWLINK_ACK_ACCEPTED);
    flush(p);
    until_messages(p, 2u);
    queue_ack(p, published(p, 1u, TOPIC_TEMP_VALUE), BORROWLINK_ACK_ACCEPTED);
    queue_rpc(p, 9u);
    queue_rpc(p, 10u);
    flush(p);
    until_messages(p, 6u);
    acked(p, 2u, 9u, BORROWLINK_ACK_ACCEPTED);
    acked(p, 4u, 10u, BORROWLINK_ACK_ACCEPTED);
    queue_ack(p, published(p, 3u, TOPIC_RPC_REPLY), BORROWLINK_ACK_ACCEPTED);
    queue_ack(p, published(p, 5u, TOPIC_RPC_REPLY), BORROWLINK_ACK_ACCEPTED);
    flush(p);
    peer_close(p);
}

/* Every reply is acknowledged together with yet another call: the node has done
 * what it came for and leaves all the same. */
static void host_never_stops_calling(peer *p)
{
    until_messages(p, 1u);
    queue_ack(p, published(p, 0u, TOPIC_MANIFEST), BORROWLINK_ACK_ACCEPTED);
    flush(p);
    until_messages(p, 2u);
    queue_ack(p, published(p, 1u, TOPIC_TEMP_VALUE), BORROWLINK_ACK_ACCEPTED);
    queue_rpc(p, 9u);
    flush(p);
    until_messages(p, 4u);
    acked(p, 2u, 9u, BORROWLINK_ACK_ACCEPTED);
    queue_rpc(p, 10u);
    queue_ack(p, published(p, 3u, TOPIC_RPC_REPLY), BORROWLINK_ACK_ACCEPTED);
    flush(p);
    until_messages(p, 5u);
    acked(p, 4u, 10u, BORROWLINK_ACK_NO_CAPACITY);
    peer_close(p);
}

/* Calls take all the ids they can before the data point has one. */
static void host_calls_before_the_data_point(peer *p)
{
    uint16_t i;

    until_messages(p, 1u);
    for (i = 0u; i < 7u; ++i) {
        queue_rpc(p, (uint16_t)(100u + i));
    }
    queue_ack(p, published(p, 0u, TOPIC_MANIFEST), BORROWLINK_ACK_ACCEPTED);
    queue_rpc(p, 107u);
    flush(p);
    /* 6 answered, 1 refused while the manifest holds an id, 1 answered; the
     * data point still finds one */
    until_messages(p, 1u + 6u * 2u + 1u + 2u + 1u);
    for (i = 0u; i < 6u; ++i) {
        acked(p, 1u + i * 2u, (uint16_t)(100u + i), BORROWLINK_ACK_ACCEPTED);
        queue_ack(p, published(p, 2u + i * 2u, TOPIC_RPC_REPLY),
                  BORROWLINK_ACK_ACCEPTED);
    }
    acked(p, 13u, 106u, BORROWLINK_ACK_NO_CAPACITY);
    acked(p, 14u, 107u, BORROWLINK_ACK_ACCEPTED);
    queue_ack(p, published(p, 15u, TOPIC_RPC_REPLY), BORROWLINK_ACK_ACCEPTED);
    queue_ack(p, published(p, 16u, TOPIC_TEMP_VALUE), BORROWLINK_ACK_ACCEPTED);
    flush(p);
    peer_close(p);
}

/* A call that crosses the node's goodbye on the wire: too late for an answer, and
 * no reason to call the exchange a failure. */
static void host_calls_after_the_goodbye(peer *p)
{
    uint8_t buf[64];

    until_messages(p, 1u);
    queue_ack(p, published(p, 0u, TOPIC_MANIFEST), BORROWLINK_ACK_ACCEPTED);
    flush(p);
    until_messages(p, 2u);
    queue_ack(p, published(p, 1u, TOPIC_TEMP_VALUE), BORROWLINK_ACK_ACCEPTED);
    flush(p);
    while (p->h.frames[p->h.frame_count - 1u].opcode !=
           BORROWLINK_OPCODE_DATA_END_STREAM) {
        ssize_t got = recv(p->fd, buf, sizeof(buf), 0);

        assert(got > 0);
        fh_receive(&p->h, buf, (size_t)got);
    }
    queue_rpc(p, 9u);
    fh_send(&p->h, BL_CHANNEL_RELIABLE, BORROWLINK_OPCODE_DATA_END_STREAM, NULL,
            0u);
    flush(p);
    assert(recv(p->fd, buf, sizeof(buf), 0) == 0); /* it leaves, silently */
}

/* Not a word from the Host: a timeout, as the exit status says. */
static void host_is_silent(peer *p)
{
    uint8_t buf[64];

    while (recv(p->fd, buf, sizeof(buf), 0) > 0) {
    }
}

/* More calls than the node can keep replies for: the others are told so. */
static void host_calls_too_often(peer *p)
{
    uint16_t i;

    until_messages(p, 1u);
    queue_ack(p, published(p, 0u, TOPIC_MANIFEST), BORROWLINK_ACK_ACCEPTED);
    flush(p);
    until_messages(p, 2u);
    queue_ack(p, published(p, 1u, TOPIC_TEMP_VALUE), BORROWLINK_ACK_ACCEPTED);
    for (i = 0u; i < 9u; ++i) {
        queue_rpc(p, (uint16_t)(100u + i));
    }
    flush(p);
    until_messages(p, 2u + 7u * 2u + 2u);
    for (i = 0u; i < 7u; ++i) {
        acked(p, 2u + i * 2u, (uint16_t)(100u + i), BORROWLINK_ACK_ACCEPTED);
        queue_ack(p, published(p, 3u + i * 2u, TOPIC_RPC_REPLY),
                  BORROWLINK_ACK_ACCEPTED);
    }
    acked(p, 16u, 107u, BORROWLINK_ACK_NO_CAPACITY);
    acked(p, 17u, 108u, BORROWLINK_ACK_NO_CAPACITY);
    flush(p);
    peer_close(p);
}

/* The manifest is refused: the node has not joined anything. */
static void host_refuses_the_manifest(peer *p)
{
    uint8_t buf[64];

    until_messages(p, 1u);
    queue_ack(p, published(p, 0u, TOPIC_MANIFEST),
              BORROWLINK_ACK_NOT_AUTHORIZED);
    flush(p);
    assert(recv(p->fd, buf, sizeof(buf), 0) == 0); /* it leaves, silently */
}

static int silent; /* the Host does not even accept the session */

/* The Host ends the session with a reason that names a timeout of its own. */
static void host_resets_with_a_timeout(peer *p)
{
    const uint8_t reason = BORROWLINK_RESET_UPSTREAM_TIMEOUT;
    uint8_t buf[64];

    until_messages(p, 1u);
    fh_send(&p->h, BL_CHANNEL_CONTROL, BORROWLINK_OPCODE_RESET, &reason, 1u);
    flush(p);
    assert(recv(p->fd, buf, sizeof(buf), 0) == 0);
}

static void run(void (*host)(peer *), const char *rpcs, int expected)
{
    struct sockaddr_in a;
    socklen_t len = sizeof(a);
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    char port[8];
    char *args[] = {"node",    "--port", port, "--token",      "t",
                    "--rpcs",  NULL,     "--timeout-ms", "1500",
                    "--quiet", NULL};
    char calls[8];
    int status = 0;
    int rc;
    pid_t child;

    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(listener >= 0 && bind(listener, (struct sockaddr *)&a, len) == 0);
    assert(listen(listener, 1) == 0);
    assert(getsockname(listener, (struct sockaddr *)&a, &len) == 0);
    (void)snprintf(port, sizeof(port), "%u", (unsigned)ntohs(a.sin_port));
    (void)snprintf(calls, sizeof(calls), "%s", rpcs);
    args[6] = calls;
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        static peer p;

        alarm(20u); /* never outlive a broken test */
        if (silent) {
            p.fd = accept(listener, NULL, NULL);
        } else {
            peer_open(&p, listener);
        }
        host(&p);
        close(p.fd);
        _exit(0);
    }
    close(listener);
    rc = node_main(10, args);
    assert(waitpid(child, &status, 0) == child);
    assert(rc == expected);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

int main(void)
{
    run(host_calls_before_the_ack, "1", 0);
    run(host_calls_twice_at_once, "2", 0);
    run(host_calls_too_often, "7", 0);
    run(host_never_stops_calling, "1", 0);
    run(host_calls_before_the_data_point, "7", 0);
    run(host_calls_after_the_goodbye, "0", 0);
    run(host_refuses_the_manifest, "1", 4);
    run(host_resets_with_a_timeout, "1", 4);
    silent = 1;
    {
        const uint32_t before = la_now_ms();
        uint32_t took;

        run(host_is_silent, "1", 3);
        took = la_now_ms() - before;
        /* --timeout-ms 1500, not the example's own 5 s for a handshake */
        assert(took >= 1500u && took < 4000u);
    }
    return 0;
}
