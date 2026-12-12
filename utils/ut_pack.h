/*
 * Packing values into a buffer and back, little endian, for the binlog and
 * the snapshots.
 */

# ifndef _UT_PACK_H_
# define _UT_PACK_H_

# include <stdint.h>
# include <stddef.h>
# include <stdbool.h>

# include "ut_dec.h"

/*
 * Every function moves *dest (or *src) past what it wrote (or read) and
 * takes it off *left. It returns the number of bytes, or -1 if they do not
 * fit in *left: then nothing is written or read, and the pointers stay.
 *
 *     char buf[256];
 *     void *p = buf;
 *     size_t left = sizeof(buf);
 *     ERR_RET(pack_uint64_le(&p, &left, order->id));
 *     ERR_RET(pack_dec(&p, &left, order->price));
 *     size_t size = sizeof(buf) - left;
 *
 * Any address will do: nothing is read or written as a wider type at it.
 */

int pack_buf(void **dest, size_t *left, const void *data, size_t len);
int unpack_buf(void **src, size_t *left, void *data, size_t len);
/* skip size bytes */
int unpack_pass(void **src, size_t *left, size_t size);

int pack_char(void **dest, size_t *left, uint8_t c);
int unpack_char(void **src, size_t *left, uint8_t *c);
int pack_bool(void **dest, size_t *left, bool b);
int unpack_bool(void **src, size_t *left, bool *b);

int pack_uint16_le(void **dest, size_t *left, uint16_t num);
int unpack_uint16_le(void **src, size_t *left, uint16_t *num);
int pack_uint32_le(void **dest, size_t *left, uint32_t num);
int unpack_uint32_le(void **src, size_t *left, uint32_t *num);
int pack_uint64_le(void **dest, size_t *left, uint64_t num);
int unpack_uint64_le(void **src, size_t *left, uint64_t *num);
int pack_int64_le(void **dest, size_t *left, int64_t num);
int unpack_int64_le(void **src, size_t *left, int64_t *num);
int pack_double_le(void **dest, size_t *left, double val);
int unpack_double_le(void **src, size_t *left, double *val);

/*
 * An unsigned integer in 1, 3, 5 or 9 bytes: below 0xfd in one byte, then
 * a mark (0xfd, 0xfe, 0xff) and 2, 4 or 8 bytes.
 */
int pack_varint_le(void **dest, size_t *left, uint64_t num);
int unpack_varint_le(void **src, size_t *left, uint64_t *num);

/*
 * A string: its length as a varint, the bytes, and a NUL. unpack_varstr
 * gives a pointer into the buffer, not a copy: it is valid as long as the
 * buffer is. The NUL is checked, so the result can be used as a C string
 * (an empty one too).
 */
int pack_varstr(void **dest, size_t *left, const char *str, size_t len);
int unpack_varstr(void **src, size_t *left, const char **str, size_t *len);

/*
 * A decimal: the scale in one byte, the coefficient in 8. unpack_dec
 * refuses a scale that dec_valid() does not accept (-1, as if it did not
 * fit), so that a damaged record can't make a bad dec_t.
 */
int pack_dec(void **dest, size_t *left, dec_t val);
int unpack_dec(void **src, size_t *left, dec_t *val);

# endif
