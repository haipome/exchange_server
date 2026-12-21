"""Check the cases of gen_dec128.c with Python's integers and fractions.

    ./gen_dec128 [count] | python3 -I check_dec128.py

Exits with 1 on any mismatch, printing the first ones.
"""
import re
import sys
from fractions import Fraction

OK, EOVERFLOW, EDIVZERO, EINVAL, EPRECISION, ESIZE = 0, -1, -2, -3, -4, -5
M = 2 ** 127
UNTOUCHED = (111, 7)


def i128(h):
    v = int(h, 16)
    return v - 2 ** 128 if v >= M else v


def fits(c):
    return -M <= c < M


def valid(s):
    return 0 <= s <= 38


def round_int(q, rm):
    """the Fraction q rounded to an integer"""
    t = q.numerator // q.denominator if q >= 0 else -((-q.numerator) // q.denominator)
    rest = abs(q - t)
    half = Fraction(1, 2)
    up = {0: False, 1: rest != 0, 2: rest >= half, 3: rest > half or (rest == half and t % 2 != 0)}[rm]
    return t + (1 if q > 0 else -1) * up


def result(c, scale):
    return (OK, c, scale) if fits(c) else (EOVERFLOW,)


def string(c, scale, trim):
    ip, fp = divmod(abs(c), 10 ** scale)
    s = str(ip) + ("." + str(fp).rjust(scale, "0") if scale else "")
    if trim and scale:
        s = s.rstrip("0").rstrip(".")
    return ("-" if c < 0 else "") + s


EXP = re.compile(rb"([+-]?)(\d*)(?:\.(\d*))?[eE]([+-]?\d+)")


def with_exp(b):
    """the value of a string with an exponent, as a Fraction, or None if
    it is not one; past 10^+-400 a stand-in of the same effect"""
    m = EXP.fullmatch(b)
    if not m or not (m.group(2) or m.group(3)):
        return None
    digits = m.group(2) + (m.group(3) or b"")
    mant = Fraction(int(digits), 10 ** len(m.group(3) or b""))
    if m.group(1) == b"-":
        mant = -mant
    ex = int(m.group(4))
    if mant != 0 and ex > 400:
        return Fraction(10 ** 200) * (1 if mant > 0 else -1)          # too large anyway
    if mant != 0 and ex < -400:
        return Fraction(1 if mant > 0 else -1, 10 ** 200)             # far below any scale
    return mant * Fraction(10) ** ex if mant != 0 else Fraction(0)


def parse(b, scale, rm):
    """dec128_from_strn: (code, coef) or (code,)"""
    if not valid(scale) or rm not in (0, 1, 2, 3):
        return (EINVAL,)
    if b"e" in b or b"E" in b:
        v = with_exp(b)
        if v is None:
            return (EINVAL,)
        c = round_int(v * 10 ** scale, rm)
        inexact = int((v * 10 ** scale).denominator != 1)
        return (inexact, c) if fits(c) else (EOVERFLOW,)
    n, p, neg = len(b), 0, False
    isdigit = lambda i: i < n and 48 <= b[i] <= 57
    if p < n and b[p] in b"+-":
        neg = b[p] == ord("-")
        p += 1
    v = nd = nfrac = 0
    first, sticky = -1, False
    while isdigit(p):
        nd += 1
        v = v * 10 + b[p] - 48
        p += 1
    if v >= 2 ** 128:
        return (EOVERFLOW,)         # too large before anything after it
    if p < n and b[p] == ord("."):
        p += 1
        while isdigit(p):
            d = b[p] - 48
            nd += 1
            if nfrac == scale:
                if first < 0:
                    first = d
                else:
                    sticky |= d != 0
            else:
                nfrac += 1
                v = v * 10 + d
            p += 1
        if v >= 2 ** 128:
            return (EOVERFLOW,)
    if p != n or nd == 0:
        return (EINVAL,)
    inexact = 0
    if nfrac < scale:
        v *= 10 ** (scale - nfrac)
    elif first > 0 or sticky:
        inexact = 1
        v += {0: 0, 1: 1, 2: first >= 5, 3: first > 5 or (first == 5 and (sticky or v % 2 == 1))}[rm]
    c = -v if neg else v
    return (inexact, c) if fits(c) else (EOVERFLOW,)


def parse_auto(b):
    if b"e" in b or b"E" in b:
        v = with_exp(b)
        if v is None:
            return (EINVAL,)
        m = EXP.fullmatch(b)
        w = max(0, len(m.group(3) or b"") - int(m.group(4)))        # decimals as written
        q, k = v.denominator, 0                                      # decimals needed: 2^a 5^b
        while q % 10 == 0 or q % 2 == 0 or q % 5 == 0:
            q, k = (q // 10, k + 1) if q % 10 == 0 else (q // 2, k + 1) if q % 2 == 0 else (q // 5, k + 1)
        if k > 38:
            t = v.numerator // v.denominator if v >= 0 else -((-v.numerator) // v.denominator)
            return (EOVERFLOW,) if not fits(t) else (EPRECISION,)
        c = int(v * 10 ** k)
        if not fits(c):
            return (EOVERFLOW,)
        s = k
        while s < min(w, 38) and fits(c * 10):
            c, s = c * 10, s + 1
        return (OK, c, s)
    i = b.find(b".")
    w = k = 0
    if i >= 0:
        j = i + 1
        while j < len(b) and 48 <= b[j] <= 57:
            w += 1
            if b[j] != 48:
                k = w
            j += 1
    if k > 38:
        r = parse(b, 0, 0)
        return r if r[0] < 0 else (EPRECISION,)
    r = parse(b, k, 0)
    if r[0] < 0:
        return r
    c, s = r[1], k
    while s < min(w, 38) and fits(c * 10):
        c, s = c * 10, s + 1
    return (OK, c, s)


bad = n = 0
ended = False
for line in sys.stdin:
    f = line.split()
    op, n = f[0], n + 1
    if op == "END":
        ended = True
        n -= 1
        continue
    if op == "K":
        nh, nl, d, q, r = (int(x, 16) for x in f[1:])
        exp, got = divmod((nh << 128) | nl, d), (q, r)
    elif op in "MDR":
        a, as_, b, bs, sc, rm, e, rc, rs = i128(f[1]), int(f[2]), i128(f[3]), int(f[4]), int(f[5]), int(f[6]), int(f[7]), i128(f[8]), int(f[9])
        A, B = Fraction(a, 10 ** as_) if valid(as_) else 0, Fraction(b, 10 ** bs) if valid(bs) else 0
        if not (valid(as_) and valid(sc) and rm in (0, 1, 2, 3) and (op == "R" or valid(bs))):
            exp = (EINVAL,)
        elif op == "D" and b == 0:
            exp = (EDIVZERO,)
        else:
            v = A * B if op == "M" else A / B if op == "D" else A
            exp = result(round_int(v * 10 ** sc, rm), sc)
        got = (e, rc, rs) if e == 0 else (e,) if (rc, rs) == UNTOUCHED else ("changed on error", e, rc, rs)
    elif op in "AS":
        a, as_, b, bs, e, rc, rs = i128(f[1]), int(f[2]), i128(f[3]), int(f[4]), int(f[5]), i128(f[6]), int(f[7])
        s = max(as_, bs)
        exp = result(a * 10 ** (s - as_) + (b if op == "A" else -b) * 10 ** (s - bs), s)
        got = (e, rc, rs) if e == 0 else (e,) if (rc, rs) == UNTOUCHED else ("changed on error", e, rc, rs)
    elif op == "C":
        a, as_, b, bs, e = i128(f[1]), int(f[2]), i128(f[3]), int(f[4]), int(f[5])
        A, B = Fraction(a, 10 ** as_), Fraction(b, 10 ** bs)
        exp, got = (A > B) - (A < B), e
    elif op == "P":
        a, as_, trim, size, e = i128(f[1]), int(f[2]), int(f[3]), int(f[4]), int(f[5])
        s = bytes.fromhex(f[6]).decode() if f[6] != "-" else ""
        if not valid(as_):
            exp = (EINVAL,)
        else:
            want = string(a, as_, trim)
            exp = (len(want), want) if size >= len(want) + 1 else (ESIZE,)
        got = (e, s) if e > 0 else (e,)
    elif op == "N":
        a, as_, e, rc, rs = i128(f[1]), int(f[2]), int(f[3]), i128(f[4]), int(f[5])
        c, s = a, as_
        if c == 0:
            s = 0
        while c != 0 and s > 0 and c % 10 == 0:
            c, s = c // 10, s - 1
        exp, got = (c, s), (rc, rs)
    elif op == "T":
        a, as_, e, rc, rs = i128(f[1]), int(f[2]), int(f[3]), i128(f[4]), int(f[5])
        if not 0 <= as_ <= 18:
            exp = (EINVAL,)
        elif not -2 ** 63 <= a < 2 ** 63:
            exp = (EOVERFLOW,)
        else:
            exp = (OK, a, as_)
        got = (e, rc, rs) if e == 0 else (e,) if (rc, rs) == UNTOUCHED else ("changed on error", e, rc, rs)
    elif op == "F":
        b = bytes.fromhex(f[1]) if f[1] != "-" else b""
        fs, rm, e, rc, rs = int(f[2]), int(f[3]), int(f[4]), i128(f[5]), int(f[6])
        r = parse(b, fs, rm)
        exp = (r[0], r[1], fs) if r[0] >= 0 else r
        got = (e, rc, rs) if e >= 0 else (e,) if (rc, rs) == UNTOUCHED else ("changed on error", e, rc, rs)
    elif op == "U":
        b = bytes.fromhex(f[1]) if f[1] != "-" else b""
        e, rc, rs = int(f[2]), i128(f[3]), int(f[4])
        exp = parse_auto(b)
        got = (e, rc, rs) if e >= 0 else (e,) if (rc, rs) == UNTOUCHED else ("changed on error", e, rc, rs)
    else:
        exp, got = "known op", op
    if exp != got:
        bad += 1
        if bad <= 10:
            print(line.strip()[:220], "\n    expected", exp, "\n    got     ", got)
if not ended:
    print("check_dec128: the input stops before its END line: gen_dec128 did not finish")
    sys.exit(1)
print(f"check_dec128: {n} cases, {bad} mismatches")
sys.exit(1 if bad else 0)
