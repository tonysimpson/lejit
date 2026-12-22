"""Runs the code that v_mem_mov() writes, and checks what it loads or stores."""

import ctypes
import itertools
import mmap
from ctypes import c_bool, c_int, c_long

import pytest

# not RSP, RBP, the frame base compiled code never changes, or R10 and R11
# which LeJIT keeps for itself
REGISTERS = [0, 1, 2, 3, 6, 7, 8, 9, 12, 13, 14, 15]
NO_INDEX = "no index"
KNOWN = "known when compiling"

BASE = 64
INDEX = 2
OFFSETS = [0, -8, 1000]
SIZES = [1, 2, 4, 8]
VALUES = [5, -1, 0x80, -0x1234, 2**31 - 1, 2**31, -(2**31), 2**32, 0x123456789A]


class Value(ctypes.Structure):
    """TestValue in src/testing.c"""

    NO_VALUE, KNOWN_WHEN_COMPILING, IN_REGISTER = range(3)
    _fields_ = [("place", c_int), ("reg", c_int), ("value", c_long)]


def value_in(place, value):
    if place == NO_INDEX:
        return Value(Value.NO_VALUE)
    if place == KNOWN:
        return Value(Value.KNOWN_WHEN_COMPILING, 0, value)
    return Value(Value.IN_REGISTER, place, value)


def in_different_registers(*places):
    registers = [place for place in places if place in REGISTERS]
    return len(registers) == len(set(registers))


@pytest.fixture(params=["near", "far"])
def data(request):
    """Memory that is near the code or too far away for a 32-bit offset."""
    flags = mmap.MAP_PRIVATE | mmap.MAP_ANONYMOUS
    if request.param == "far":
        flags |= mmap.MAP_32BIT  # at a low address
    return (ctypes.c_char * 2048).from_buffer(mmap.mmap(-1, 2048, flags=flags))


def addresses(data, size):
    """Every way to give an address, and where in data it is."""
    base = ctypes.addressof(data) + BASE
    for base_place, index_place, offset in itertools.product(
        [KNOWN, *REGISTERS], [NO_INDEX, KNOWN, *REGISTERS], OFFSETS
    ):
        if not in_different_registers(base_place, index_place):
            continue
        position = BASE + offset + (0 if index_place == NO_INDEX else INDEX * size)
        yield (
            (base_place, index_place, offset),
            (value_in(base_place, base), value_in(index_place, INDEX), c_long(offset)),
            position,
        )


@pytest.mark.parametrize("signed", [True, False], ids=["signed", "unsigned"])
@pytest.mark.parametrize("size", SIZES)
def test_load(lejit_testing, data, size, signed):
    load = lejit_testing.test_load
    load.restype = c_long
    data.raw = bytes((i * 7 + 0x85) % 256 for i in range(2048))
    wrong = []
    for places, address, position in addresses(data, size):
        stored = data.raw[position : position + size]
        want = c_long(int.from_bytes(stored, "little", signed=signed)).value
        got = load(*address, SIZES.index(size), c_bool(signed))
        if got != want:
            wrong.append((places, hex(want), hex(got)))
    assert wrong == []


def wrong_stores(lejit_testing, data, size, place, value):
    before = bytes(range(256)) * 8
    stored = value.to_bytes(8, "little", signed=True)[:size]
    for places, address, position in addresses(data, size):
        if not in_different_registers(place, *places[:2]):
            continue
        data.raw = before
        lejit_testing.test_store(
            value_in(place, value), *address, SIZES.index(size), c_bool(True)
        )
        if data.raw != before[:position] + stored + before[position + size :]:
            yield places


@pytest.mark.parametrize("register", REGISTERS)
@pytest.mark.parametrize("size", SIZES)
def test_store_register(lejit_testing, data, size, register):
    value = 0x0807060504030201
    assert list(wrong_stores(lejit_testing, data, size, register, value)) == []


@pytest.mark.parametrize("value", VALUES)
@pytest.mark.parametrize("size", SIZES)
def test_store_known_value(lejit_testing, data, size, value):
    assert list(wrong_stores(lejit_testing, data, size, KNOWN, value)) == []
