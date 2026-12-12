#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "ut_pack.h"
static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)
int main(void)
{
    unsigned char raw[512];
    /* at an odd address: no wide access may be made there */
    void *p = raw + 1; size_t left = sizeof(raw) - 1;
    dec_t price = DEC_INIT(6543210, 2), neg = DEC_INIT(INT64_MIN, 18);
    CHECK(pack_char(&p, &left, 0xab) == 1);
    CHECK(pack_bool(&p, &left, true) == 1);
    CHECK(pack_uint16_le(&p, &left, 0xbeef) == 2);
    CHECK(pack_uint32_le(&p, &left, 0xdeadbeef) == 4);
    CHECK(pack_uint64_le(&p, &left, UINT64_MAX - 5) == 8);
    CHECK(pack_int64_le(&p, &left, -42) == 8);
    CHECK(pack_double_le(&p, &left, -0.125) == 8);
    uint64_t vs[] = { 0, 0xfc, 0xfd, 0xffff, 0x10000, 0xffffffffu, 0x100000000ULL, UINT64_MAX };
    int lens[] = { 1, 1, 3, 3, 5, 5, 9, 9 };
    for (int i = 0; i < 8; i++) CHECK(pack_varint_le(&p, &left, vs[i]) == lens[i]);
    CHECK(pack_varstr(&p, &left, "BTCUSDT", 7) == 9);
    CHECK(pack_varstr(&p, &left, NULL, 0) == 2);
    CHECK(pack_dec(&p, &left, price) == 9);
    CHECK(pack_dec(&p, &left, neg) == 9);
    CHECK(pack_buf(&p, &left, "xyz", 3) == 3);
    CHECK((unsigned char *)p - raw - 1 == (long)(sizeof(raw) - 1 - left));
    /* little endian on the wire */
    CHECK(raw[3] == 0xef && raw[4] == 0xbe);

    size_t size = sizeof(raw) - 1 - left;
    void *q = raw + 1; size_t l = size;
    uint8_t c; bool b; uint16_t u16; uint32_t u32; uint64_t u64; int64_t i64; double d;
    CHECK(unpack_char(&q, &l, &c) == 1 && c == 0xab);
    CHECK(unpack_bool(&q, &l, &b) == 1 && b);
    CHECK(unpack_uint16_le(&q, &l, &u16) == 2 && u16 == 0xbeef);
    CHECK(unpack_uint32_le(&q, &l, &u32) == 4 && u32 == 0xdeadbeef);
    CHECK(unpack_uint64_le(&q, &l, &u64) == 8 && u64 == UINT64_MAX - 5);
    CHECK(unpack_int64_le(&q, &l, &i64) == 8 && i64 == -42);
    CHECK(unpack_double_le(&q, &l, &d) == 8 && d == -0.125);
    for (int i = 0; i < 8; i++) CHECK(unpack_varint_le(&q, &l, &u64) == lens[i] && u64 == vs[i]);
    const char *s; size_t sl;
    CHECK(unpack_varstr(&q, &l, &s, &sl) == 9 && sl == 7 && strcmp(s, "BTCUSDT") == 0);
    CHECK(unpack_varstr(&q, &l, &s, &sl) == 2 && sl == 0 && s[0] == 0);
    dec_t x;
    CHECK(unpack_dec(&q, &l, &x) == 9 && x.coef == price.coef && x.scale == 2);
    CHECK(unpack_dec(&q, &l, &x) == 9 && x.coef == INT64_MIN && x.scale == 18);
    char three[3];
    CHECK(unpack_buf(&q, &l, three, 3) == 3 && memcmp(three, "xyz", 3) == 0);
    CHECK(l == 0 && unpack_char(&q, &l, &c) == -1);

    /* not enough room: -1, nothing moved */
    unsigned char small[8]; void *sp = small; size_t sleft = 8;
    CHECK(pack_dec(&sp, &sleft, price) == -1 && sp == small && sleft == 8);
    CHECK(pack_varstr(&sp, &sleft, "1234567", 7) == -1 && sp == small && sleft == 8);
    CHECK(pack_varstr(&sp, &sleft, "123456", 6) == 8 && sleft == 0);
    /* damaged input */
    unsigned char bad[16] = { 3, 'a', 'b', 'c', 'X' };       /* no NUL */
    void *bp = bad; size_t bl = 5;
    CHECK(unpack_varstr(&bp, &bl, &s, &sl) == -1 && bp == bad && bl == 5);
    bl = 3; CHECK(unpack_varstr(&bp, &bl, &s, &sl) == -1);   /* cut short */
    unsigned char bd[9] = { 19 };                            /* scale 19 */
    void *dp = bd; size_t dl = 9;
    CHECK(unpack_dec(&dp, &dl, &x) == -1 && dp == bd);
    unsigned char bv[2] = { 0xfe, 1 }; void *vp = bv; size_t vl = 2;
    CHECK(unpack_varint_le(&vp, &vl, &u64) == -1 && vp == bv);
    printf(fails ? "%d failures\n" : "pack ok\n", fails);
    return fails != 0;
}
