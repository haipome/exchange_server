/*
 * Packing values into a buffer and back, see ut_pack.h.
 */

# include <string.h>
# include <endian.h>

# include "ut_pack.h"

/* write len bytes at *dest and move past them */
static int put(void **dest, size_t *left, const void *data, size_t len)
{
    if (*left < len)
        return -1;
    memcpy(*dest, data, len);
    *dest = (unsigned char *)*dest + len;
    *left -= len;
    return (int)len;
}

/* read len bytes at *src and move past them */
static int get(void **src, size_t *left, void *data, size_t len)
{
    if (*left < len)
        return -1;
    memcpy(data, *src, len);
    *src = (unsigned char *)*src + len;
    *left -= len;
    return (int)len;
}

int pack_buf(void **dest, size_t *left, const void *data, size_t len)
{
    return put(dest, left, data, len);
}

int unpack_buf(void **src, size_t *left, void *data, size_t len)
{
    return get(src, left, data, len);
}

int unpack_pass(void **src, size_t *left, size_t size)
{
    if (*left < size)
        return -1;
    *src = (unsigned char *)*src + size;
    *left -= size;
    return (int)size;
}

int pack_char(void **dest, size_t *left, uint8_t c)
{
    return put(dest, left, &c, 1);
}

int unpack_char(void **src, size_t *left, uint8_t *c)
{
    return get(src, left, c, 1);
}

int pack_bool(void **dest, size_t *left, bool b)
{
    return pack_char(dest, left, b ? 1 : 0);
}

int unpack_bool(void **src, size_t *left, bool *b)
{
    uint8_t c;
    if (unpack_char(src, left, &c) < 0)
        return -1;
    *b = c != 0;
    return 1;
}

int pack_uint16_le(void **dest, size_t *left, uint16_t num)
{
    num = htole16(num);
    return put(dest, left, &num, 2);
}

int unpack_uint16_le(void **src, size_t *left, uint16_t *num)
{
    uint16_t v;
    if (get(src, left, &v, 2) < 0)
        return -1;
    *num = le16toh(v);
    return 2;
}

int pack_uint32_le(void **dest, size_t *left, uint32_t num)
{
    num = htole32(num);
    return put(dest, left, &num, 4);
}

int unpack_uint32_le(void **src, size_t *left, uint32_t *num)
{
    uint32_t v;
    if (get(src, left, &v, 4) < 0)
        return -1;
    *num = le32toh(v);
    return 4;
}

int pack_uint64_le(void **dest, size_t *left, uint64_t num)
{
    num = htole64(num);
    return put(dest, left, &num, 8);
}

int unpack_uint64_le(void **src, size_t *left, uint64_t *num)
{
    uint64_t v;
    if (get(src, left, &v, 8) < 0)
        return -1;
    *num = le64toh(v);
    return 8;
}

int pack_int64_le(void **dest, size_t *left, int64_t num)
{
    return pack_uint64_le(dest, left, (uint64_t)num);
}

int unpack_int64_le(void **src, size_t *left, int64_t *num)
{
    uint64_t v;
    if (unpack_uint64_le(src, left, &v) < 0)
        return -1;
    *num = (int64_t)v;
    return 8;
}

int pack_double_le(void **dest, size_t *left, double val)
{
    uint64_t bits;
    memcpy(&bits, &val, 8);
    return pack_uint64_le(dest, left, bits);
}

int unpack_double_le(void **src, size_t *left, double *val)
{
    uint64_t bits;
    if (unpack_uint64_le(src, left, &bits) < 0)
        return -1;
    memcpy(val, &bits, 8);
    return 8;
}

int pack_varint_le(void **dest, size_t *left, uint64_t num)
{
    unsigned char buf[9];
    size_t len;
    if (num < 0xfd) {
        buf[0] = (unsigned char)num;
        len = 1;
    } else if (num <= 0xffff) {
        uint16_t v = htole16((uint16_t)num);
        buf[0] = 0xfd;
        memcpy(buf + 1, &v, 2);
        len = 3;
    } else if (num <= 0xffffffffu) {
        uint32_t v = htole32((uint32_t)num);
        buf[0] = 0xfe;
        memcpy(buf + 1, &v, 4);
        len = 5;
    } else {
        uint64_t v = htole64(num);
        buf[0] = 0xff;
        memcpy(buf + 1, &v, 8);
        len = 9;
    }
    return put(dest, left, buf, len);
}

int unpack_varint_le(void **src, size_t *left, uint64_t *num)
{
    if (*left < 1)
        return -1;
    const unsigned char *p = *src;
    size_t len;
    uint64_t v;
    if (p[0] < 0xfd) {
        len = 1;
        v = p[0];
    } else if (p[0] == 0xfd) {
        uint16_t x;
        len = 3;
        if (*left < len)
            return -1;
        memcpy(&x, p + 1, 2);
        v = le16toh(x);
    } else if (p[0] == 0xfe) {
        uint32_t x;
        len = 5;
        if (*left < len)
            return -1;
        memcpy(&x, p + 1, 4);
        v = le32toh(x);
    } else {
        uint64_t x;
        len = 9;
        if (*left < len)
            return -1;
        memcpy(&x, p + 1, 8);
        v = le64toh(x);
    }
    *num = v;
    *src = (unsigned char *)*src + len;
    *left -= len;
    return (int)len;
}

int pack_varstr(void **dest, size_t *left, const char *str, size_t len)
{
    void *start = *dest;
    size_t start_left = *left;
    int n = pack_varint_le(dest, left, len);
    if (n < 0)
        return -1;
    if (*left < len + 1) {
        /* nothing written: the length goes back as well */
        *dest = start;
        *left = start_left;
        return -1;
    }
    if (len > 0)
        put(dest, left, str, len);
    put(dest, left, "", 1);
    return n + (int)len + 1;
}

int unpack_varstr(void **src, size_t *left, const char **str, size_t *len)
{
    void *start = *src;
    size_t start_left = *left;
    uint64_t n;
    int k = unpack_varint_le(src, left, &n);
    if (k < 0)
        return -1;
    const char *p = *src;
    if (n >= *left || p[n] != '\0') {
        /* cut short, or no NUL where it should be */
        *src = start;
        *left = start_left;
        return -1;
    }
    *str = p;
    if (len)
        *len = (size_t)n;
    *src = (unsigned char *)*src + n + 1;
    *left -= n + 1;
    return k + (int)n + 1;
}

int pack_dec(void **dest, size_t *left, dec_t val)
{
    unsigned char buf[9];
    uint64_t coef = htole64((uint64_t)val.coef);
    buf[0] = (unsigned char)val.scale;
    memcpy(buf + 1, &coef, 8);
    return put(dest, left, buf, 9);
}

int unpack_dec(void **src, size_t *left, dec_t *val)
{
    if (*left < 9)
        return -1;
    const unsigned char *p = *src;
    uint64_t coef;
    memcpy(&coef, p + 1, 8);
    dec_t d = { (int64_t)le64toh(coef), p[0] };
    if (!dec_valid(d))
        return -1;
    *val = d;
    *src = (unsigned char *)*src + 9;
    *left -= 9;
    return 9;
}
