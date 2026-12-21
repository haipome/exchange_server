/*
 * ut_dec against ref_dec.c (the plain version before it was optimized), on
 * random inputs: the same results, the same error codes, the output left
 * the same on an error.
 *
 *     ./test_dec [count]
 */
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

/*
 * from_str from the reference: drop the decimals past `scale` from the
 * first run of digits after the first dot, read the rest as written and
 * pad it to `scale`, which is the DOWN result; then step one unit away
 * from zero if the dropped digits ask for it.
 */
static int ref_from_scale_plain(ref_dec_t *r, const char *s, size_t len, int scale, int round)
{
  if (scale < 0 || scale > 18 || round < 0 || round > 3) return REF_DEC_EINVAL;
  char u[512]; size_t m = 0, i = 0;
  char drop[512]; size_t nd = 0;
  int intdigits = 0;
  while (i < len && s[i] != '.') { intdigits += s[i] >= '0' && s[i] <= '9'; u[m++] = s[i++]; }
  if (i < len) {
    /* ".5" at scale 0 is 0, but "." is not a number: write "0." */
    if (!intdigits && scale == 0 && i + 1 < len && s[i+1] >= '0' && s[i+1] <= '9') u[m++] = '0';
    u[m++] = s[i++];
    for (int k = 0; i < len && s[i] >= '0' && s[i] <= '9'; i++, k++) { if (k < scale) u[m++] = s[i]; else drop[nd++] = s[i]; }
    while (i < len) u[m++] = s[i++];
  }
  ref_dec_t x = {111,7}, y = {111,7};
  int e = ref_dec_from_strn(&x, u, m);
  if (e != 0) return e;
  e = ref_dec_rescale(&y, x, scale, REF_DEC_ROUND_DOWN);
  if (e != 0) return e;
  int up = 0, inexact = 0;
  if (nd > 0) {
    int first = drop[0] - '0', rest = 0;
    for (size_t k = 1; k < nd; k++) rest |= drop[k] != '0';
    int odd = (int)(y.coef & 1);       /* the parity of |coef| */
    inexact = first != 0 || rest;
    if (round == 1) up = first != 0 || rest;
    if (round == 2) up = first >= 5;
    if (round == 3) up = first > 5 || (first == 5 && (rest || odd));
  }
  if (!up) { *r = y; return inexact; }
  ref_dec_t one = { s[0] == '-' ? -1 : 1, scale };
  e = ref_dec_add(r, y, one);
  return e != 0 ? e : inexact;
}

#define CHECK(name, e1, e2, r1, r2) do { n++; if ((e1)!=(e2) || ((e1)==0 && ((r1).coef!=(r2).coef || (r1).scale!=(r2).scale))) { if (bad++ < 10) printf("%s a=%lld/%lld b=%lld/%lld s=%d rm=%d: new %d (%lld,%lld) ref %d (%lld,%lld)\n", name, (long long)a.coef,(long long)a.scale,(long long)b.coef,(long long)b.scale, sc, rm, e1,(long long)(r1).coef,(long long)(r1).scale, e2,(long long)(r2).coef,(long long)(r2).scale); } } while (0)
/*
 * s with the first run of decimals cut after `keep` of them; "0." in
 * place of "." when no digit would be left
 */
static size_t cut(char *u, const char *s, size_t len, size_t keep)
{
  size_t m = 0, i = 0;
  int intd = 0;
  while (i < len && s[i] != '.') { intd |= s[i] >= '0' && s[i] <= '9'; u[m++] = s[i++]; }
  if (i == len) return m;
  i++;                                          /* the dot */
  size_t run = 0;
  while (i + run < len && s[i + run] >= '0' && s[i + run] <= '9') run++;
  if (!intd && keep == 0 && run > 0) u[m++] = '0';
  u[m++] = '.';
  for (size_t q = 0; q < keep && q < run; q++) u[m++] = s[i + q];
  for (size_t q = i + run; q < len; q++) u[m++] = s[q];
  return m;
}

/*
 * from_str_auto from the reference, which reads the scale as written:
 * with the trailing zeros past the 18th decimal, or past what fits, cut
 * from the string. A nonzero decimal past the 18th is DEC_EPRECISION,
 * after a bad string or a too large integer part.
 */
static int ref_auto_plain(ref_dec_t *r, const char *s, size_t len)
{
  size_t i = 0, w = 0, k = 0;
  while (i < len && s[i] != '.') i++;
  for (size_t j = i + 1; j < len && s[j] >= '0' && s[j] <= '9'; j++) { w++; if (s[j] != '0') k = w; }
  char u[512];
  ref_dec_t x = {111,7};
  if (k > 18) {
    int e = ref_dec_from_strn(&x, u, cut(u, s, len, 0));
    return e != 0 ? e : DEC_EPRECISION;
  }
  size_t top = w < 18 ? w : 18;
  int e = 0;
  for (size_t keep = top; ; keep--) {          /* the most decimals that fit */
    x = (ref_dec_t){111,7};
    e = ref_dec_from_strn(&x, u, cut(u, s, len, keep));
    if (e != REF_DEC_EOVERFLOW || keep == k) break;
  }
  if (e == 0) *r = x;
  return e;
}

/*
 * A string with an exponent, written out without it, as text: the digits
 * with the dot moved by the exponent ("1.234e2" -> "123.4", "15e-3" ->
 * "0.015"), so that the plain reference reads it. 0: not a valid string
 * with an exponent; 1: written in u; 2 or 3: an exponent past +-100,
 * with *zero telling a zero mantissa.
 */
static int unexp(const char *s, size_t len, char *u, size_t *ulen, int *zero)
{
  size_t i = 0, m = 0; char d[256]; size_t nd = 0, nint = 0;
  if (i < len && (s[i] == '-' || s[i] == '+')) { if (s[i] == '-') u[m++] = '-'; i++; }
  while (i < len && s[i] >= '0' && s[i] <= '9' && nd < 200) { d[nd++] = s[i++]; nint++; }
  if (i < len && s[i] == '.') { i++; while (i < len && s[i] >= '0' && s[i] <= '9' && nd < 200) d[nd++] = s[i++]; }
  if (nd == 0 || i >= len || (s[i] != 'e' && s[i] != 'E')) return 0;
  i++;
  int eneg = 0;
  if (i < len && (s[i] == '-' || s[i] == '+')) eneg = s[i++] == '-';
  size_t e0 = i; long ex = 0;
  while (i < len && s[i] >= '0' && s[i] <= '9') { if (ex < 100000) ex = ex * 10 + (s[i] - '0'); i++; }
  if (i == e0 || i != len) return 0;
  if (eneg) ex = -ex;
  *zero = 1;
  for (size_t q = 0; q < nd; q++) if (d[q] != '0') *zero = 0;
  if (ex > 100) return 2;
  if (ex < -100) return 3;
  long P = (long)nint + ex;                       /* the dot after P digits */
  if (P <= 0) {
    u[m++] = '0'; u[m++] = '.';
    for (long q = 0; q < -P; q++) u[m++] = '0';
    for (size_t q = 0; q < nd; q++) u[m++] = d[q];
  } else if ((size_t)P >= nd) {
    for (size_t q = 0; q < nd; q++) u[m++] = d[q];
    for (long q = 0; q < P - (long)nd; q++) u[m++] = '0';
  } else {
    for (long q = 0; q < P; q++) u[m++] = d[q];
    u[m++] = '.';
    for (size_t q = (size_t)P; q < nd; q++) u[m++] = d[q];
  }
  *ulen = m;
  return 1;
}

static int has_e(const char *s, size_t len)
{
  for (size_t i = 0; i < len; i++) if (s[i] == 'e' || s[i] == 'E') return 1;
  return 0;
}

static int ref_from_scale(ref_dec_t *r, const char *s, size_t len, int scale, int round)
{
  if (scale < 0 || scale > 18 || round < 0 || round > 3) return REF_DEC_EINVAL;
  if (!has_e(s, len)) return ref_from_scale_plain(r, s, len, scale, round);
  char u[512]; size_t ulen; int zero;
  switch (unexp(s, len, u, &ulen, &zero)) {
  case 0: return REF_DEC_EINVAL;
  case 1: return ref_from_scale_plain(r, u, ulen, scale, round);
  case 2: if (!zero) return REF_DEC_EOVERFLOW; *r = (ref_dec_t){ 0, scale }; return 0;
  default:                                      /* far below 10^-18: all rounded off */
    if (zero) { *r = (ref_dec_t){ 0, scale }; return 0; }
    *r = (ref_dec_t){ round == 1 ? (s[0] == '-' ? -1 : 1) : 0, scale };
    return 1;
  }
}

static int ref_auto(ref_dec_t *r, const char *s, size_t len)
{
  if (!has_e(s, len)) return ref_auto_plain(r, s, len);
  char u[512]; size_t ulen; int zero;
  switch (unexp(s, len, u, &ulen, &zero)) {
  case 0: return REF_DEC_EINVAL;
  case 1: return ref_auto_plain(r, u, ulen);
  case 2: if (!zero) return REF_DEC_EOVERFLOW; *r = (ref_dec_t){ 0, 0 }; return 0;
  default: if (!zero) return DEC_EPRECISION; *r = (ref_dec_t){ 0, 18 }; return 0;
  }
}

int main(int argc, char **argv) {
  long N = argc > 1 ? atol(argv[1]) : 3000000;
  for (long i = 0; i < N; i++) {
    int64_t ac = rv(), bc = rv();
    int as = rnd()%21 - 1, bs = rnd()%21 - 1;           /* now and then a bad scale */
    if (rnd()%8) { as = rnd()%19; bs = rnd()%19; }
    int sc = rnd()%8 ? (int)(rnd()%19) : (int)(rnd()%23) - 2;
    int rm = rnd()%16 ? (int)(rnd()%4) : (int)(rnd()%6) - 1;
    dec_t a = { ac, as }, b = { bc, bs }, r1 = { 111, 7 };
    ref_dec_t A = { ac, as }, B = { bc, bs }, r2 = { 111, 7 };
    int e1, e2;
    if (rnd() % 4 == 0) { b.scale = a.scale; B.scale = A.scale; }
    if (as >= 0 && as <= 18 && bs >= 0 && bs <= 18) {   /* the inline add/sub/cmp take valid inputs only */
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

    /* strings: valid values there and back, and random changes of them */
    if (as >= 0 && as <= 18) {
      char b1[DEC_STR_SIZE + 8], b2[DEC_STR_SIZE + 8];
      size_t sz = rnd()%6 ? sizeof b1 : rnd()%24;
      memset(b1, 'Z', sizeof b1); memset(b2, 'Z', sizeof b2);
      int l1 = dec_to_str(b1, sz, a, false), l2 = ref_dec_to_str(b2, sz, A);
      n++; if (l1 != l2 || memcmp(b1, b2, sizeof b1)) { if (bad++ < 10) printf("to_str %lld/%d sz %zu: %d '%s' vs %d '%s'\n", (long long)ac, as, sz, l1, b1, l2, b2); }
      /* trim: the same as the reference on the normalized value */
      memset(b1, 'Z', sizeof b1); memset(b2, 'Z', sizeof b2);
      l1 = dec_to_str(b1, sz, a, true); l2 = ref_dec_to_str(b2, sz, ref_dec_normalize(A));
      n++; if (l1 != l2 || memcmp(b1, b2, sizeof b1)) { if (bad++ < 10) printf("to_str trim %lld/%d sz %zu: %d '%s' vs %d '%s'\n", (long long)ac, as, sz, l1, b1, l2, b2); }
      char t[64];
      ref_dec_to_str(t, sizeof t, A);
      size_t len = strlen(t);
      int m = rnd() % 6;
      if (m == 1) { t[rnd()%(len+1)] = "0123456789.+-x \0e"[rnd()%17]; len = strlen(t) + (rnd()%2); if (len > strlen(t)) len = strlen(t); }
      else if (m == 2 && len < 40) { size_t z = rnd()%25; memmove(t + 1 + z, t + 1, len); for (size_t q=0;q<z;q++) t[1+q] = (rnd()%3)?'0':"123456789."[rnd()%10]; len += z; t[len] = 0; }
      else if (m >= 4 && len < 40) {    /* an exponent, often near the digits */
        long ex = rnd() % 8 ? (long)(rnd() % 61) - 30 : (long)(rnd() % 400) - 200;
        len += (size_t)sprintf(t + len, "%s%s%0*ld", rnd() % 4 ? "e" : "E", ex >= 0 && rnd() % 3 == 0 ? "+" : "", (int)(rnd() % 3) + 1, ex);
        if (rnd() % 8 == 0) t[rnd() % len] = "0123456789.+-eE"[rnd() % 15];
      }
      else if (m == 3 && len < 40) { size_t z = rnd()%25; for (size_t q=0;q<z;q++) t[len+q] = (rnd()%4)?'0':"123456789."[rnd()%10]; len += z; t[len] = 0; }
      dec_t p1 = {111,7}; ref_dec_t p2 = {111,7};
      int fs = rnd()%4 ? (int)A.scale + (int)(rnd()%5) - 2 : (int)(rnd()%23) - 2;   /* near the written scale, now and then bad */
      int fr = rnd()%32 ? (int)(rnd()%4) : (int)(rnd()%6) - 1;
      e1 = dec_from_strn(&p1, t, len, fs, fr);
      e2 = ref_from_scale(&p2, t, len, fs, fr);
      n++; if (e1 != e2 || p1.coef != p2.coef || p1.scale != p2.scale) { if (bad++ < 10) printf("from_str '%.*s' scale %d round %d: new %d (%lld,%lld) ref %d (%lld,%lld)\n", (int)len, t, fs, fr, e1,(long long)p1.coef,(long long)p1.scale, e2,(long long)p2.coef,(long long)p2.scale); }

      p1 = (dec_t){111,7}; p2 = (ref_dec_t){111,7};
      e1 = dec_from_strn_auto(&p1, t, len); e2 = ref_auto(&p2, t, len);
      n++; if (e1 != e2 || p1.coef != p2.coef || p1.scale != p2.scale) { if (bad++ < 10) printf("from_str_auto '%.*s': new %d (%lld,%lld) ref %d (%lld,%lld)\n", (int)len, t, e1,(long long)p1.coef,(long long)p1.scale, e2,(long long)p2.coef,(long long)p2.scale); }

      /* to_str and back gives the same value */
      if (dec_to_str(b1, sizeof b1, a, false) > 0) {
        dec_t back = {111,7};
        n++; if (dec_from_str(&back, b1, (int)a.scale, (int)(rnd()%4)) != DEC_OK || back.coef != a.coef || back.scale != a.scale) { if (bad++ < 10) printf("round trip %lld/%d\n", (long long)ac, as); }
      }
    }
  }
  const char *fixed[] = { "", "-", "+", ".", "-.", "5.", ".5", "1..2", "1.2.3", "00000000000000000000000001", "18446744073709551615", "18446744073709551616", "-9223372036854775808", "9223372036854775808", "0.0000000000000000000", "1.0000000000000000001", "1.0000000000000000000x", "99999999999999999999.5", "-0", "+0.5" };
  for (size_t i = 0; i < sizeof fixed / sizeof *fixed; i++) {
    dec_t p1 = {111,7}; ref_dec_t p2 = {111,7};
    {
      dec_t q1 = {111,7}; ref_dec_t q2 = {111,7};
      int e1 = dec_from_str_auto(&q1, fixed[i]), e2 = ref_auto(&q2, fixed[i], strlen(fixed[i]));
      n++; if (e1 != e2 || q1.coef != q2.coef || q1.scale != q2.scale) { bad++; printf("fixed auto '%s': new %d ref %d\n", fixed[i], e1, e2); }
    }
    for (int fs = 0; fs <= 18; fs++)
      for (int fr = 0; fr < 4; fr++) {
        p1 = (dec_t){111,7}; p2 = (ref_dec_t){111,7};
        int e1 = dec_from_str(&p1, fixed[i], fs, fr), e2 = ref_from_scale(&p2, fixed[i], strlen(fixed[i]), fs, fr);
        n++; if (e1 != e2 || p1.coef != p2.coef || p1.scale != p2.scale) { bad++; printf("fixed '%s' scale %d round %d: new %d ref %d\n", fixed[i], fs, fr, e1, e2); }
      }
  }
  printf("%ld checks, %ld mismatches\n", n, bad);
  return bad != 0;
}
