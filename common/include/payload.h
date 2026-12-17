#ifndef CHAT_PAYLOAD_H
#define CHAT_PAYLOAD_H

#include <stddef.h>
#include <stdint.h>

/* Cursor-style payload field codec (docs/payload.md).
 * All integers are Big-Endian; strings are uint16 length + bytes (no NUL).
 * On failure a cursor never advances and outputs are left untouched. */

typedef enum {
    PL_OK              = 0,
    PL_ERR_INVALID_ARG = -200,
    PL_ERR_NO_SPACE    = -201,
    PL_ERR_TRUNCATED   = -202,
    PL_ERR_TOO_LONG    = -203,
    PL_ERR_INVALID     = -204
} PlError;

typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t len;
} PlWriter;

typedef struct {
    const uint8_t *buf;
    size_t len;
    size_t pos;
} PlReader;

void pl_writer_init(PlWriter *w, uint8_t *buf, size_t cap);
int pl_put_u8(PlWriter *w, uint8_t v);
int pl_put_u16(PlWriter *w, uint16_t v);
int pl_put_u32(PlWriter *w, uint32_t v);
int pl_put_u64(PlWriter *w, uint64_t v);
/* Writes len (uint16) + s[0..len). s may be NULL only when len == 0. */
int pl_put_str(PlWriter *w, const char *s, size_t len);

void pl_reader_init(PlReader *r, const uint8_t *buf, size_t len);
int pl_get_u8(PlReader *r, uint8_t *out);
int pl_get_u16(PlReader *r, uint16_t *out);
int pl_get_u32(PlReader *r, uint32_t *out);
int pl_get_u64(PlReader *r, uint64_t *out);
/* Zero-copy: *out points into r->buf (not NUL-terminated). */
int pl_get_str(PlReader *r, size_t max_len,
               const uint8_t **out, uint16_t *out_len);
/* Copies into dst and NUL-terminates; fails if len >= dst_cap or the
 * content contains NUL. */
int pl_get_str_copy(PlReader *r, char *dst, size_t dst_cap);

#endif /* CHAT_PAYLOAD_H */
