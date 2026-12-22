/* The CBOR reader of examples/linux-node on input a peer chose. */
#include <assert.h>
#include <stdint.h>

#include <cbor_min.h>

static int skip(const uint8_t *p, size_t n, size_t *pos)
{
    cbor_r r;
    int result;

    cbor_r_init(&r, p, n);
    result = cbor_r_skip(&r);
    *pos = r.pos;
    return result;
}

static void test_skip_reads_whole_items(void)
{
    static const uint8_t item[] = {0xa2, 0x01, 0x82, 0x02, 0x03, 0x61, 0x61, 0xa0, 0x07};
    size_t pos = 0u;
    size_t cut;

    assert(skip(item, sizeof(item), &pos) == 0 && pos == sizeof(item) - 1u);
    for (cut = 0u; cut < sizeof(item) - 1u; ++cut) {
        assert(skip(item, cut, &pos) == -1);
    }
}

static void test_a_count_the_input_cannot_hold_is_refused(void)
{
    /* 2^63 pairs: twice that is 0 in 64 bits */
    static const uint8_t map[] = {0xbb, 0x80, 0, 0, 0, 0, 0, 0, 0, 0x01, 0x02};
    static const uint8_t array[] = {0x9b, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x01, 0x02};
    static const uint8_t one_short[] = {0xa2, 0x01, 0x02, 0x03};
    size_t pos = 0u;

    assert(skip(map, sizeof(map), &pos) == -1);
    assert(skip(array, sizeof(array), &pos) == -1);
    assert(skip(one_short, sizeof(one_short), &pos) == -1);
}

static void test_an_error_stays(void)
{
    static const uint8_t bytes[] = {0x01, 0xf5};
    cbor_r r;
    const char *s;
    size_t n;

    cbor_r_init(&r, bytes, sizeof(bytes));
    assert(cbor_r_text(&r, &s, &n) == -1); /* not a text: consumed its head */
    assert(cbor_r_skip(&r) == -1);         /* 0xf5 must not look like an item */
}

int main(void)
{
    test_skip_reads_whole_items();
    test_a_count_the_input_cannot_hold_is_refused();
    test_an_error_stays();
    return 0;
}
