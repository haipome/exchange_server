"""Generate and check the reciprocals of 5^k used by udiv_pow10() in ut_dec.c.

u / 10^k == (u >> k) / 5^k == ((u >> k) * m) >> (N + l), for every 64-bit u,
with N = 64 - k, l = ceil(log2 5^k), m = ceil(2^(N+l) / 5^k)
(Hacker's Delight, chapter 10). Run: python3 gen_pow10.py
"""
import random

for k in range(1, 20):
    d = 5 ** k
    n_bits = 64 - k
    l = (d - 1).bit_length()
    m = -(-(1 << (n_bits + l)) // d)
    shift = n_bits + l
    assert m < (1 << 64), k
    rnd = random.Random(k)
    p = 10 ** k
    tests = [0, 1, 2 ** 64 - 1, 2 ** 63, 2 ** 63 - 1]
    tests += [rnd.getrandbits(64) for _ in range(100000)]
    for j in range(1, 2000):
        tests += [t for t in (p * j - 1, p * j, p * j + 1) if 0 <= t < 2 ** 64]
    top = (2 ** 64 - 1) // p * p
    tests += [top - 1, top, top + p - 1 if top + p - 1 < 2 ** 64 else top]
    for u in tests:
        assert ((u >> k) * m) >> shift == u // p, (k, u)
    print(f"    {{ 0x{m:016X}ULL, {shift - 64} }},   /* 10^{k} */")
