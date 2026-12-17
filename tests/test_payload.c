#include "payload.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

/* Registration payload from docs/packet.md §4.9 (independent source of
 * truth): "alice" / "secret" / "Alice", 22 bytes. */
static const uint8_t REGISTER_PAYLOAD[22] = {
    0x00, 0x05, 0x61, 0x6C, 0x69, 0x63, 0x65,
    0x00, 0x06, 0x73, 0x65, 0x63, 0x72, 0x65, 0x74,
    0x00, 0x05, 0x41, 0x6C, 0x69, 0x63, 0x65
};

static void test_put_integers_big_endian(void) {
    uint8_t buf[32];
    PlWriter w;
    pl_writer_init(&w, buf, sizeof buf);

    assert(pl_put_u8(&w, 0xAB) == PL_OK);
    assert(pl_put_u16(&w, 0x0102) == PL_OK);
    assert(pl_put_u32(&w, 0x01020304U) == PL_OK);
    assert(pl_put_u64(&w, 0x0102030405060708ULL) == PL_OK);
    assert(w.len == 15);

    const uint8_t expected[15] = {
        0xAB,
        0x01, 0x02,
        0x01, 0x02, 0x03, 0x04,
        0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08
    };
    assert(memcmp(buf, expected, sizeof expected) == 0);
}

static void test_put_register_payload_matches_spec(void) {
    uint8_t buf[64];
    PlWriter w;
    pl_writer_init(&w, buf, sizeof buf);

    assert(pl_put_str(&w, "alice", 5) == PL_OK);
    assert(pl_put_str(&w, "secret", 6) == PL_OK);
    assert(pl_put_str(&w, "Alice", 5) == PL_OK);
    assert(w.len == 22);
    assert(memcmp(buf, REGISTER_PAYLOAD, sizeof REGISTER_PAYLOAD) == 0);

    /* empty string: just a zero length prefix; NULL allowed when len 0 */
    assert(pl_put_str(&w, NULL, 0) == PL_OK);
    assert(w.len == 24);
    assert(buf[22] == 0x00 && buf[23] == 0x00);
}

static void test_put_no_space_keeps_cursor(void) {
    uint8_t buf[5];
    PlWriter w;
    pl_writer_init(&w, buf, sizeof buf);

    assert(pl_put_u16(&w, 0x1111) == PL_OK);
    assert(pl_put_u32(&w, 0x22222222U) == PL_ERR_NO_SPACE);
    assert(w.len == 2);
    assert(pl_put_u64(&w, 1) == PL_ERR_NO_SPACE);
    assert(w.len == 2);
    /* "abc" needs 2 + 3 = 5 bytes but only 3 remain */
    assert(pl_put_str(&w, "abc", 3) == PL_ERR_NO_SPACE);
    assert(w.len == 2);
    /* exactly fills the buffer */
    assert(pl_put_str(&w, "x", 1) == PL_OK);
    assert(w.len == 5);
    assert(pl_put_u8(&w, 0) == PL_ERR_NO_SPACE);
    assert(w.len == 5);
}

static void test_put_str_too_long(void) {
    static uint8_t buf[70000];
    static char big[65536];
    memset(big, 'a', sizeof big);
    PlWriter w;
    pl_writer_init(&w, buf, sizeof buf);

    assert(pl_put_str(&w, big, 65536) == PL_ERR_TOO_LONG);
    assert(w.len == 0);
    assert(pl_put_str(&w, big, 65535) == PL_OK);
    assert(w.len == 65537);
    assert(buf[0] == 0xFF && buf[1] == 0xFF);
}

static void test_get_integers_big_endian(void) {
    const uint8_t data[15] = {
        0xAB,
        0x01, 0x02,
        0x01, 0x02, 0x03, 0x04,
        0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08
    };
    PlReader r;
    pl_reader_init(&r, data, sizeof data);

    uint8_t u8 = 0;
    uint16_t u16 = 0;
    uint32_t u32 = 0;
    uint64_t u64 = 0;
    assert(pl_get_u8(&r, &u8) == PL_OK && u8 == 0xAB);
    assert(pl_get_u16(&r, &u16) == PL_OK && u16 == 0x0102);
    assert(pl_get_u32(&r, &u32) == PL_OK && u32 == 0x01020304U);
    assert(pl_get_u64(&r, &u64) == PL_OK && u64 == 0x0102030405060708ULL);
    assert(r.pos == 15);
}

static void test_get_register_payload_from_spec(void) {
    PlReader r;
    pl_reader_init(&r, REGISTER_PAYLOAD, sizeof REGISTER_PAYLOAD);

    const uint8_t *s = NULL;
    uint16_t slen = 0;
    assert(pl_get_str(&r, 64, &s, &slen) == PL_OK);
    assert(slen == 5 && memcmp(s, "alice", 5) == 0);
    /* zero-copy: points into the source buffer */
    assert(s == REGISTER_PAYLOAD + 2);

    char pwd[129];
    assert(pl_get_str_copy(&r, pwd, sizeof pwd) == PL_OK);
    assert(strcmp(pwd, "secret") == 0);

    char name[65];
    assert(pl_get_str_copy(&r, name, sizeof name) == PL_OK);
    assert(strcmp(name, "Alice") == 0);
    assert(r.pos == 22);
}

static void test_get_truncated_keeps_cursor(void) {
    const uint8_t data[3] = {0x00, 0x05, 0x61}; /* claims 5, has 1 */
    PlReader r;
    pl_reader_init(&r, data, sizeof data);

    uint32_t u32 = 0xDEADBEEFU;
    assert(pl_get_u32(&r, &u32) == PL_ERR_TRUNCATED);
    assert(r.pos == 0 && u32 == 0xDEADBEEFU);

    uint64_t u64 = 7;
    assert(pl_get_u64(&r, &u64) == PL_ERR_TRUNCATED);
    assert(r.pos == 0 && u64 == 7);

    const uint8_t *s = NULL;
    uint16_t slen = 99;
    assert(pl_get_str(&r, 64, &s, &slen) == PL_ERR_TRUNCATED);
    assert(r.pos == 0 && s == NULL && slen == 99);

    char dst[16] = "keep";
    assert(pl_get_str_copy(&r, dst, sizeof dst) == PL_ERR_TRUNCATED);
    assert(r.pos == 0 && strcmp(dst, "keep") == 0);

    /* only 1 byte: even the length prefix is cut */
    PlReader r1;
    pl_reader_init(&r1, data, 1);
    assert(pl_get_str(&r1, 64, &s, &slen) == PL_ERR_TRUNCATED);
    uint16_t u16 = 0;
    assert(pl_get_u16(&r1, &u16) == PL_ERR_TRUNCATED);
    assert(r1.pos == 0);

    PlReader r0;
    pl_reader_init(&r0, data, 0);
    uint8_t u8 = 0;
    assert(pl_get_u8(&r0, &u8) == PL_ERR_TRUNCATED);
}

static void test_get_str_too_long(void) {
    PlReader r;
    pl_reader_init(&r, REGISTER_PAYLOAD, sizeof REGISTER_PAYLOAD);

    const uint8_t *s = NULL;
    uint16_t slen = 0;
    /* "alice" is 5 bytes; max_len 4 rejects it */
    assert(pl_get_str(&r, 4, &s, &slen) == PL_ERR_TOO_LONG);
    assert(r.pos == 0);
    /* max_len 5 accepts it (boundary) */
    assert(pl_get_str(&r, 5, &s, &slen) == PL_OK);

    /* "secret" is 6 bytes: dst_cap 6 has no room for NUL */
    char dst[7] = "keep";
    assert(pl_get_str_copy(&r, dst, 6) == PL_ERR_TOO_LONG);
    assert(r.pos == 7 && strcmp(dst, "keep") == 0);
    assert(pl_get_str_copy(&r, dst, 7) == PL_OK);
    assert(strcmp(dst, "secret") == 0);
}

static void test_get_str_copy_rejects_embedded_nul(void) {
    const uint8_t data[5] = {0x00, 0x03, 'a', 0x00, 'b'};
    PlReader r;
    pl_reader_init(&r, data, sizeof data);

    char dst[16] = "keep";
    assert(pl_get_str_copy(&r, dst, sizeof dst) == PL_ERR_INVALID);
    assert(r.pos == 0 && strcmp(dst, "keep") == 0);

    /* zero-copy getter does not interpret content */
    const uint8_t *s = NULL;
    uint16_t slen = 0;
    assert(pl_get_str(&r, 16, &s, &slen) == PL_OK && slen == 3);
}

static void test_null_args(void) {
    uint8_t buf[8];
    PlWriter w;
    pl_writer_init(&w, buf, sizeof buf);
    assert(pl_put_u8(NULL, 1) == PL_ERR_INVALID_ARG);
    assert(pl_put_u16(NULL, 1) == PL_ERR_INVALID_ARG);
    assert(pl_put_u32(NULL, 1) == PL_ERR_INVALID_ARG);
    assert(pl_put_u64(NULL, 1) == PL_ERR_INVALID_ARG);
    assert(pl_put_str(NULL, "a", 1) == PL_ERR_INVALID_ARG);
    assert(pl_put_str(&w, NULL, 1) == PL_ERR_INVALID_ARG);
    assert(w.len == 0);

    PlReader r;
    pl_reader_init(&r, REGISTER_PAYLOAD, sizeof REGISTER_PAYLOAD);
    uint8_t u8;
    uint16_t u16;
    uint32_t u32;
    uint64_t u64;
    const uint8_t *s;
    char dst[8];
    assert(pl_get_u8(NULL, &u8) == PL_ERR_INVALID_ARG);
    assert(pl_get_u8(&r, NULL) == PL_ERR_INVALID_ARG);
    assert(pl_get_u16(&r, NULL) == PL_ERR_INVALID_ARG);
    assert(pl_get_u32(&r, NULL) == PL_ERR_INVALID_ARG);
    assert(pl_get_u64(&r, NULL) == PL_ERR_INVALID_ARG);
    (void)u16; (void)u32; (void)u64;
    assert(pl_get_str(&r, 64, NULL, &u16) == PL_ERR_INVALID_ARG);
    assert(pl_get_str(&r, 64, &s, NULL) == PL_ERR_INVALID_ARG);
    assert(pl_get_str_copy(&r, NULL, 8) == PL_ERR_INVALID_ARG);
    assert(pl_get_str_copy(&r, dst, 0) == PL_ERR_INVALID_ARG);
    assert(r.pos == 0);
}

int main(void) {
    test_put_integers_big_endian();
    test_put_register_payload_matches_spec();
    test_put_no_space_keeps_cursor();
    test_put_str_too_long();
    test_get_integers_big_endian();
    test_get_register_payload_from_spec();
    test_get_truncated_keeps_cursor();
    test_get_str_too_long();
    test_get_str_copy_rejects_embedded_nul();
    test_null_args();
    printf("test_payload: all tests passed\n");
    return 0;
}
