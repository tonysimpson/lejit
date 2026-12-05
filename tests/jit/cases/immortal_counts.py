# Compiled code never writes an immortal object's count, as CPython
# never does, so a page of immortals stays shared after fork. The case
# makes an immortal float alone on a page, makes the page read-only and
# runs compiled loops that take and drop references to it: a write to its
# count is a crash.
import ctypes
import sys

libc = ctypes.CDLL(None, use_errno=True)
libc.mmap.restype = ctypes.c_void_p
libc.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int,
                      ctypes.c_int, ctypes.c_int, ctypes.c_long]
libc.mprotect.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int]
PROT_READ, PROT_WRITE = 1, 2
MAP_PRIVATE, MAP_ANONYMOUS = 2, 0x20
PAGE = 4096


def has_immortals():
    before = sys.getrefcount(None)
    held = [None] * 10
    return sys.getrefcount(None) == before


def immortal_float(value):
    """a float whose count word is None's, alone on a page never unmapped"""
    page = libc.mmap(None, PAGE, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)
    if page in (None, ctypes.c_void_p(-1).value):
        raise OSError(ctypes.get_errno(), 'mmap')
    ctypes.memmove(page, id(value), sys.getsizeof(value))
    ctypes.memmove(page, id(None), ctypes.sizeof(ctypes.c_ssize_t))
    return page, ctypes.cast(page, ctypes.py_object).value


def read_only(page, on):
    prot = PROT_READ if on else PROT_READ | PROT_WRITE
    if libc.mprotect(page, PAGE, prot) != 0:
        raise OSError(ctypes.get_errno(), 'mprotect')


IMMORTAL = has_immortals()
if IMMORTAL:
    PAGE_AT, HALF = immortal_float(1.5)
else:
    PAGE_AT, HALF = None, 1.5
# read from a list at run time, so compiled code doesn't know it
HELD = [HALF]


class Holder:
    pass


def passed_back(value):
    return value


def takes_and_drops(n):
    x = HELD[0]
    if PAGE_AT is not None:
        read_only(PAGE_AT, True)
    items = []
    h = Holder()
    total = 0.0
    for i in range(n):
        items.append(x)
        h.value = x
        y = x
        items[0] = y
        total += y
        pair = (x, HALF)
        a, b = pair
        found = {'k': a}
        total += passed_back(b) + found['k']
    del h.value
    if PAGE_AT is not None:
        read_only(PAGE_AT, False)
    return total, len(items)


CASES = [
    ('takes_and_drops', [(200,)],
     {} if IMMORTAL else
     {'skip': 'this Python has no immortal objects'}),
]
