#include "payload.h"

#include <string.h>

/* --- writer --- */

void pl_writer_init(PlWriter *w, uint8_t *buf, size_t cap) {
    if (w == NULL) {
        return;
    }
    w->buf = buf;
    w->cap = (buf != NULL) ? cap : 0;
    w->len = 0;
}

/* Reserve n bytes at the write cursor; NULL when they do not fit. */
static uint8_t *w_reserve(PlWriter *w, size_t n) {
    if (w->cap - w->len < n) {
        return NULL;
    }
    uint8_t *p = w->buf + w->len;
    w->len += n;
    return p;
}

/* Big-Endian store of the low `n` bytes of v. */
static void store_be(uint8_t *p, uint64_t v, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        p[i] = (uint8_t)(v >> (8U * (n - 1U - i)));
    }
}

static int put_uint(PlWriter *w, uint64_t v, size_t n) {
    if (w == NULL) {
        return PL_ERR_INVALID_ARG;
    }
    uint8_t *p = w_reserve(w, n);
    if (p == NULL) {
        return PL_ERR_NO_SPACE;
    }
    store_be(p, v, n);
    return PL_OK;
}

int pl_put_u8(PlWriter *w, uint8_t v) { return put_uint(w, v, 1); }
int pl_put_u16(PlWriter *w, uint16_t v) { return put_uint(w, v, 2); }
int pl_put_u32(PlWriter *w, uint32_t v) { return put_uint(w, v, 4); }
int pl_put_u64(PlWriter *w, uint64_t v) { return put_uint(w, v, 8); }

int pl_put_str(PlWriter *w, const char *s, size_t len) {
    if (w == NULL || (s == NULL && len > 0)) {
        return PL_ERR_INVALID_ARG;
    }
    if (len > 0xFFFFU) {
        return PL_ERR_TOO_LONG;
    }
    uint8_t *p = w_reserve(w, 2 + len);
    if (p == NULL) {
        return PL_ERR_NO_SPACE;
    }
    store_be(p, len, 2);
    if (len > 0) {
        memcpy(p + 2, s, len);
    }
    return PL_OK;
}

/* --- reader --- */

void pl_reader_init(PlReader *r, const uint8_t *buf, size_t len) {
    if (r == NULL) {
        return;
    }
    r->buf = buf;
    r->len = (buf != NULL) ? len : 0;
    r->pos = 0;
}

static uint64_t load_be(const uint8_t *p, size_t n) {
    uint64_t v = 0;
    for (size_t i = 0; i < n; ++i) {
        v = (v << 8) | p[i];
    }
    return v;
}

/* Peek n bytes at the read cursor without advancing; NULL if short. */
static const uint8_t *r_peek(const PlReader *r, size_t at, size_t n) {
    if (at > r->len || r->len - at < n) {
        return NULL;
    }
    return r->buf + at;
}

static int get_uint(PlReader *r, uint64_t *out, size_t n) {
    const uint8_t *p = r_peek(r, r->pos, n);
    if (p == NULL) {
        return PL_ERR_TRUNCATED;
    }
    *out = load_be(p, n);
    r->pos += n;
    return PL_OK;
}

int pl_get_u8(PlReader *r, uint8_t *out) {
    if (r == NULL || out == NULL) {
        return PL_ERR_INVALID_ARG;
    }
    uint64_t v;
    int rc = get_uint(r, &v, 1);
    if (rc == PL_OK) {
        *out = (uint8_t)v;
    }
    return rc;
}

int pl_get_u16(PlReader *r, uint16_t *out) {
    if (r == NULL || out == NULL) {
        return PL_ERR_INVALID_ARG;
    }
    uint64_t v;
    int rc = get_uint(r, &v, 2);
    if (rc == PL_OK) {
        *out = (uint16_t)v;
    }
    return rc;
}

int pl_get_u32(PlReader *r, uint32_t *out) {
    if (r == NULL || out == NULL) {
        return PL_ERR_INVALID_ARG;
    }
    uint64_t v;
    int rc = get_uint(r, &v, 4);
    if (rc == PL_OK) {
        *out = (uint32_t)v;
    }
    return rc;
}

int pl_get_u64(PlReader *r, uint64_t *out) {
    if (r == NULL || out == NULL) {
        return PL_ERR_INVALID_ARG;
    }
    return get_uint(r, out, 8);
}

/* Locate the string at the cursor without advancing.
 * On success *content and *len describe it, and *next is the cursor after it. */
static int peek_str(const PlReader *r, const uint8_t **content,
                    uint16_t *len, size_t *next) {
    const uint8_t *p = r_peek(r, r->pos, 2);
    if (p == NULL) {
        return PL_ERR_TRUNCATED;
    }
    uint16_t n = (uint16_t)load_be(p, 2);
    const uint8_t *c = r_peek(r, r->pos + 2, n);
    if (c == NULL) {
        return PL_ERR_TRUNCATED;
    }
    *content = c;
    *len = n;
    *next = r->pos + 2 + n;
    return PL_OK;
}

int pl_get_str(PlReader *r, size_t max_len,
               const uint8_t **out, uint16_t *out_len) {
    if (r == NULL || out == NULL || out_len == NULL) {
        return PL_ERR_INVALID_ARG;
    }
    const uint8_t *c;
    uint16_t n;
    size_t next;
    int rc = peek_str(r, &c, &n, &next);
    if (rc != PL_OK) {
        return rc;
    }
    if (n > max_len) {
        return PL_ERR_TOO_LONG;
    }
    *out = c;
    *out_len = n;
    r->pos = next;
    return PL_OK;
}

int pl_get_str_copy(PlReader *r, char *dst, size_t dst_cap) {
    if (r == NULL || dst == NULL || dst_cap == 0) {
        return PL_ERR_INVALID_ARG;
    }
    const uint8_t *c;
    uint16_t n;
    size_t next;
    int rc = peek_str(r, &c, &n, &next);
    if (rc != PL_OK) {
        return rc;
    }
    if (n >= dst_cap) {
        return PL_ERR_TOO_LONG;
    }
    if (n > 0 && memchr(c, '\0', n) != NULL) {
        return PL_ERR_INVALID;
    }
    memcpy(dst, c, n);
    dst[n] = '\0';
    r->pos = next;
    return PL_OK;
}
