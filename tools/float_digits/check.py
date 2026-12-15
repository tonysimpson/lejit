#!/usr/bin/env python3
"""Compares LeJIT's float repr digits (src/Objects/pfloatdigits.c) with
CPython's PyOS_double_to_string(x, 'r', 0, Py_DTSF_ADD_DOT_0, NULL) over
about 1.2 * 10**9 doubles, in parallel processes. Needs a checked build
(LEJIT_DEV_TRACE=1) of lejit importable by this Python, for
lejit._core._float_repr_check.

    python3 tools/float_digits/check.py [--jobs N] [--scale S]

--scale divides every count (10 for a tenth of the run). The sets:
random bit patterns, random subnormals, the first subnormals, bit
patterns either side of every power of 2 (each exponent's boundary), of
every power of 10 and of the points where repr switches to the exponent
form (1e16, 1e-4), the whole numbers up to 10**8 and below 2**53, and
random whole numbers below 2**53.
"""
import argparse, multiprocessing, os, struct, sys, time

# the lejit built in place in this checkout
sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.abspath(__file__)))))

BITS, RANDOM, WHOLE, RANDOM_WHOLE, RANDOM_SUBNORMAL = range(5)


def bits_of(x):
    return struct.unpack('<Q', struct.pack('<d', x))[0]


def jobs(scale):
    out = []

    def add(kind, start, count, chunk=10**7):
        count = max(1, count // scale)
        while count > 0:
            n = min(chunk, count)
            out.append((kind, start, n))
            if kind in (BITS, WHOLE):
                start += n
            else:
                start += 1   # the next seed
            count -= n
    add(RANDOM, 1, 9 * 10**8)
    add(RANDOM_SUBNORMAL, 1 << 40, 5 * 10**7)
    add(BITS, 1, 5 * 10**7)                         # the first subnormals
    near = 5000 // min(scale, 100)
    for e in range(1, 2048):                        # each exponent's boundary
        out.append((BITS, (e << 52) - near, 2 * near))
        out.append((BITS, (1 << 63) | (e << 52) - near, 2 * near))
    for e in range(-325, 310):                      # powers of 10
        out.append((BITS, bits_of(float('1e%d' % e)) - 1000, 2000))
    for x in (1e16, 1e-4, 1e-5, 9999999999999998.0, 1e17, 1e15, 1e-3):
        add(BITS, bits_of(x) - 10**6, 2 * 10**6)
    add(WHOLE, 0, 10**8)                            # whole numbers
    add(WHOLE, 2**53 - 10**7, 10**7)
    add(RANDOM_WHOLE, 1 << 50, 10**8)
    return out


def run(job):
    import lejit._core
    try:
        lejit._core._float_repr_check(*job)
    except AssertionError as e:
        return job, str(e)
    return job, None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--jobs', type=int, default=multiprocessing.cpu_count())
    ap.add_argument('--scale', type=int, default=1)
    a = ap.parse_args()
    todo = jobs(a.scale)
    total = sum(n for _, _, n in todo)
    t = time.time()
    bad = 0
    with multiprocessing.Pool(a.jobs) as pool:
        for job, wrong in pool.imap_unordered(run, todo):
            if wrong:
                bad += 1
                print('FAIL', job, wrong, flush=True)
    print('ok %d doubles in %d runs, %d runs differ, %.0f s'
          % (total, len(todo), bad, time.time() - t))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
