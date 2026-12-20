"""Runs the code that v_mem_mov() writes, and checks what it loads or stores."""

import ctypes
import mmap
from ctypes import c_int, c_long
from pathlib import Path

import pytest

KNOWN = -1  # a value that is known when compiling, so it isn't in a register
NO_INDEX = -2
# not RSP, or R10 and R11 which LeJIT keeps for itself
REGISTERS = [0, 1, 2, 3, 5, 6, 7, 8, 9, 12, 13, 14, 15]
BASE = 64
INDEX = 2
SIZES = [1, 2, 4, 8]

ADDRESSES = [
    (base_reg, index_reg, offset)
    for base_reg in [KNOWN, *REGISTERS]
    for index_reg in [NO_INDEX, KNOWN, *REGISTERS]
    for offset in [0, -8, 1000]
    if base_reg != index_reg or base_reg == KNOWN
]

STORED = [5, -1, 0x80, -0x1234, 2**31 - 1, 2**31, -(2**31), 2**32, 0x123456789A]


@pytest.fixture(scope="module")
def moves(compile_c):
    return compile_c(Path("tests/memory_moves.c").read_text())


@pytest.fixture(scope="module")
def code():
    map_32bit = 0x40  # at a low address, so other memory is far away
    flags = mmap.MAP_PRIVATE | mmap.MAP_ANONYMOUS | map_32bit
    prot = mmap.PROT_READ | mmap.PROT_WRITE | mmap.PROT_EXEC
    memory = mmap.mmap(-1, 8192, flags=flags, prot=prot)
    return (ctypes.c_char * 8192).from_buffer(memory)


@pytest.fixture(params=["near", "far"])
def data(request, code):
    """Memory that is near the code or too far away for a 32-bit offset."""
    if request.param == "near":
        return (ctypes.c_char * 2048).from_buffer(code, 4096)
    return ctypes.create_string_buffer(2048)


def position(size, index_reg, offset):
    return BASE + offset + (0 if index_reg == NO_INDEX else INDEX * size)


def address_args(code, data, size, signed, base_reg, index_reg, offset):
    scale = SIZES.index(size)
    base = ctypes.addressof(data) + BASE
    return (code, scale, signed, base_reg, c_long(base), index_reg, c_long(INDEX)) + (
        c_long(offset),
    )


@pytest.mark.parametrize("signed", [True, False], ids=["signed", "unsigned"])
@pytest.mark.parametrize("size", SIZES)
def test_load(moves, code, data, size, signed):
    moves.load.restype = c_long
    data.raw = bytes((i * 7 + 0x85) % 256 for i in range(2048))
    wrong = []
    for base_reg, index_reg, offset in ADDRESSES:
        start = position(size, index_reg, offset)
        want = int.from_bytes(data.raw[start : start + size], "little", signed=signed)
        args = address_args(code, data, size, signed, base_reg, index_reg, offset)
        got = moves.load(*args)
        if got != c_long(want).value:
            wrong.append((base_reg, index_reg, offset, hex(want), hex(got)))
    assert wrong == []


def store_and_check(moves, code, data, size, address, value_reg, value):
    before = bytes(range(256)) * 8
    data.raw = before
    args = address_args(code, data, size, True, *address)
    moves.store(*args, value_reg, c_long(value))
    _, index_reg, offset = address
    start = position(size, index_reg, offset)
    stored = value.to_bytes(8, "little", signed=True)[:size]
    return data.raw == before[:start] + stored + before[start + size :]


@pytest.mark.parametrize("size", SIZES)
def test_store_register(moves, code, data, size):
    wrong = [
        (*address, value_reg)
        for address in ADDRESSES
        for value_reg in REGISTERS
        if value_reg not in address[:2]
        and not store_and_check(
            moves, code, data, size, address, value_reg, 0x0807060504030201
        )
    ]
    assert wrong == []


@pytest.mark.parametrize("value", STORED)
@pytest.mark.parametrize("size", SIZES)
def test_store_known_value(moves, code, data, size, value):
    wrong = [
        address
        for address in ADDRESSES
        if not store_and_check(moves, code, data, size, address, KNOWN, value)
    ]
    assert wrong == []
