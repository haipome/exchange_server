/* ut_dec 和优化前的版本（ref_dec.c）逐项对拍：结果、错误码、出错时输出不变 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "ut_dec.h"
#include "ref_dec.h"
static uint64_t s = 0x2545F4914F6CDD1DULL;
static uint64_t rnd(void){ s^=s<<13; s^=s>>7; s^=s<<17; return s; }
static int64_t rv(void){
  switch (rnd()%7) {
  case 0: return (int64_t)rnd();
  case 1: return (int64_t)(rnd()%2001)-1000;
  case 2: return (int64_t)(rnd()%2000000000)-1000000000;
  case 3: return ((int64_t[]){INT64_MAX,INT64_MIN,INT64_MAX-1,INT64_MIN+1,0,1,-1,5,-5,15,25,50,-50})[rnd()%13];
  case 4: { int64_t m=((int64_t)(rnd()%100000)-50000); for(int i=rnd()%14;i>0;i--) m*=10; return m + ((rnd()%3)==0 ? 5 : 0); }
  case 5: return (int64_t)(rnd() >> (rnd()%63)) * ((rnd()&1)?1:-1);
  default: return (int64_t)((rnd()%3037000499ULL)) * ((rnd()&1)?1:-1);
  }
}
static long bad = 0, n = 0;
#define CHECK(name, e1, e2, r1, r2) do { n++; if ((e1)!=(e2) || ((e1)==0 && ((r1).coef!=(r2).coef || (r1).scale!=(r2).scale))) { if (bad++ < 10) printf("%s a=%lld/%lld b=%lld/%lld s=%d rm=%d: new %d (%lld,%lld) ref %d (%lld,%lld)\n", name, (long long)a.coef,(long long)a.scale,(long long)b.coef,(long long)b.scale, sc, rm, e1,(long long)(r1).coef,(long long)(r1).scale, e2,(long long)(r2).coef,(long long)(r2).scale); } } while (0)
int main(int argc, char **argv) {
  long N = argc > 1 ? atol(argv[1]) : 3000000;
  for (long i = 0; i < N; i++) {
    int64_t ac = rv(), bc = rv();
    int as = rnd()%21 - 1, bs = rnd()%21 - 1;           /* 偶尔非法的 scale */
    if (rnd()%8) { as = rnd()%19; bs = rnd()%19; }
    int sc = rnd()%8 ? (int)(rnd()%19) : (int)(rnd()%23) - 2;
    int rm = rnd()%16 ? (int)(rnd()%4) : (int)(rnd()%6) - 1;
    dec_t a = { ac, as }, b = { bc, bs }, r1 = { 111, 7 };
    ref_dec_t A = { ac, as }, B = { bc, bs }, r2 = { 111, 7 };
    int e1, e2;
    if (rnd() % 4 == 0) { b.scale = a.scale; B.scale = A.scale; }
    if (as >= 0 && as <= 18 && bs >= 0 && bs <= 18) {   /* add/sub/cmp 的内联路径要求合法输入 */
      e1 = dec_add(&r1, a, b); e2 = ref_dec_add(&r2, A, B); CHECK("add", e1, e2, r1, r2);
      r1 = (dec_t){111,7}; r2 = (ref_dec_t){111,7};
      e1 = dec_sub(&r1, a, b); e2 = ref_dec_sub(&r2, A, B); CHECK("sub", e1, e2, r1, r2);
      n++; if (dec_cmp(a, b) != ref_dec_cmp(A, B)) { if (bad++ < 10) printf("cmp %lld/%lld %lld/%lld\n", (long long)ac,(long long)as,(long long)bc,(long long)bs); }
    }
    r1 = (dec_t){111,7}; r2 = (ref_dec_t){111,7};
    e1 = dec_mul(&r1, a, b, sc, rm); e2 = ref_dec_mul(&r2, A, B, sc, rm); CHECK("mul", e1, e2, r1, r2);
    r1 = (dec_t){111,7}; r2 = (ref_dec_t){111,7};
    e1 = dec_div(&r1, a, b, sc, rm); e2 = ref_dec_div(&r2, A, B, sc, rm); CHECK("div", e1, e2, r1, r2);
    r1 = (dec_t){111,7}; r2 = (ref_dec_t){111,7};
    e1 = dec_rescale(&r1, a, sc, rm); e2 = ref_dec_rescale(&r2, A, sc, rm); CHECK("rescale", e1, e2, r1, r2);

    /* 字符串：合法数值的往返，以及随机变异的字符串 */
    if (as >= 0 && as <= 18) {
      char b1[DEC_STR_SIZE + 8], b2[DEC_STR_SIZE + 8];
      size_t sz = rnd()%6 ? sizeof b1 : rnd()%24;
      memset(b1, 'Z', sizeof b1); memset(b2, 'Z', sizeof b2);
      int l1 = dec_to_str(b1, sz, a), l2 = ref_dec_to_str(b2, sz, A);
      n++; if (l1 != l2 || memcmp(b1, b2, sizeof b1)) { if (bad++ < 10) printf("to_str %lld/%d sz %zu: %d '%s' vs %d '%s'\n", (long long)ac, as, sz, l1, b1, l2, b2); }
      char t[64];
      ref_dec_to_str(t, sizeof t, A);
      size_t len = strlen(t);
      int m = rnd() % 4;
      if (m == 1) { t[rnd()%(len+1)] = "0123456789.+-x \0e"[rnd()%17]; len = strlen(t) + (rnd()%2); if (len > strlen(t)) len = strlen(t); }
      else if (m == 2 && len < 40) { size_t z = rnd()%25; memmove(t + 1 + z, t + 1, len); for (size_t q=0;q<z;q++) t[1+q] = (rnd()%3)?'0':"123456789."[rnd()%10]; len += z; t[len] = 0; }
      else if (m == 3 && len < 40) { size_t z = rnd()%25; for (size_t q=0;q<z;q++) t[len+q] = (rnd()%4)?'0':"123456789."[rnd()%10]; len += z; t[len] = 0; }
      dec_t p1 = {111,7}; ref_dec_t p2 = {111,7};
      e1 = dec_from_strn(&p1, t, len); e2 = ref_dec_from_strn(&p2, t, len);
      n++; if (e1 != e2 || p1.coef != p2.coef || p1.scale != p2.scale) { if (bad++ < 10) printf("from_str '%.*s': new %d (%lld,%lld) ref %d (%lld,%lld)\n", (int)len, t, e1,(long long)p1.coef,(long long)p1.scale, e2,(long long)p2.coef,(long long)p2.scale); }
    }
  }
  const char *fixed[] = { "", "-", "+", ".", "-.", "5.", ".5", "1..2", "1.2.3", "00000000000000000000000001", "18446744073709551615", "18446744073709551616", "-9223372036854775808", "9223372036854775808", "0.0000000000000000000", "1.0000000000000000001", "1.0000000000000000000x", "99999999999999999999.5", "-0", "+0.5" };
  for (size_t i = 0; i < sizeof fixed / sizeof *fixed; i++) {
    dec_t p1 = {111,7}; ref_dec_t p2 = {111,7};
    int e1 = dec_from_str(&p1, fixed[i]), e2 = ref_dec_from_str(&p2, fixed[i]);
    n++; if (e1 != e2 || p1.coef != p2.coef || p1.scale != p2.scale) { bad++; printf("fixed '%s': new %d ref %d\n", fixed[i], e1, e2); }
  }
  printf("%ld checks, %ld mismatches\n", n, bad);
  return bad != 0;
}
