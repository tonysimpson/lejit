#!/usr/bin/env python3
"""Writes src/Objects/pfloatdigits_table.h, the table of 10**e as 126-bit
numbers that pfloatdigits.c's Schubfach code multiplies by: for each e in
[E_MIN, E_MAX], g = floor(10**e / 2**r) + 1, where r = floor(log2(10**e))
- 125, so 2**125 <= g < 2**126. Also checks the integer approximations of
logarithms that pfloatdigits.c uses, over the range they are used in.

    python3 tools/float_digits/make_table.py > src/Objects/pfloatdigits_table.h
"""
from fractions import Fraction
import math

E_MIN, E_MAX = -292, 324     # -k for k in [floor(log10(2**-1074)), floor(log10(2**971))]


def floor_log2(x):
    """floor(log2(x)) of a positive Fraction, exactly"""
    n = x.numerator.bit_length() - x.denominator.bit_length()
    while Fraction(2) ** n > x:
        n -= 1
    while Fraction(2) ** (n + 1) <= x:
        n += 1
    return n


def floor_log10(x):
    """floor(log10(x)) of a positive Fraction, exactly"""
    n = int(math.floor(math.log10(float(x)))) if 1e-300 < x < 1e300 else 0
    while Fraction(10) ** n > x:
        n -= 1
    while Fraction(10) ** (n + 1) <= x:
        n += 1
    return n


def check_logs():
    # pfloatdigits.c's flog10pow2, flog10_three_quarters_pow2, flog2pow10
    for e in range(-1500, 1501):
        assert (e * 661971961083) >> 41 == floor_log10(Fraction(2) ** e), e
        assert (e * 661971961083 - 274743187321) >> 41 == \
            floor_log10(Fraction(3, 4) * Fraction(2) ** e), e
    for e in range(-400, 401):
        assert (e * 913124641741) >> 38 == floor_log2(Fraction(10) ** e), e


def main():
    check_logs()
    print('/* Made by tools/float_digits/make_table.py: for e from %d to %d,'
          % (E_MIN, E_MAX))
    print('   floor(10**e / 2**r) + 1 with r = floor(log2(10**e)) - 125, as its'
          ' high and')
    print('   low 64 bits */')
    print('#define LE_G_E_MIN (%d)' % E_MIN)
    print('#define LE_G_E_MAX %d' % E_MAX)
    print('static const uint64_t le_g_table[][2] = {')
    for e in range(E_MIN, E_MAX + 1):
        p = Fraction(10) ** e
        r = floor_log2(p) - 125
        g = math.floor(p / Fraction(2) ** r) + 1
        assert 2 ** 125 <= g < 2 ** 126
        print('    {0x%016xu, 0x%016xu},' % (g >> 64, g & (2 ** 64 - 1)))
    print('};')


main()
