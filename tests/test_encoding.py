"""Checks each instruction macro in iencoding.h against the GNU assembler.

The comment above a macro says which instruction it should write:

    /* @asm: mov {r}, qword ptr [{rm}{o:offset}] */
    #define MOV_R_O(r, rm, o) ...

A placeholder is {parameter} for a 64-bit register, or {parameter:kind} for
one of the KINDS below.
"""

import ctypes
import itertools
import re
import subprocess
from pathlib import Path

import pytest

R64 = "rax rcx rdx rbx rsp rbp rsi rdi r8 r9 r10 r11 r12 r13 r14 r15".split()
R32 = "eax ecx edx ebx esp ebp esi edi".split() + [f"r{i}d" for i in range(8, 16)]
R8 = "al cl dl bl spl bpl sil dil".split() + [f"r{i}b" for i in range(8, 16)]
CONDITIONS = "o no b ae e ne be a s ns p np l ge le g".split()
ARITHMETIC = "add or adc sbb and sub xor cmp".split()


def numbers(*values, sign=""):
    return [(value, format(value, sign)) for value in values]


# the values to try, each with how it's written in assembly
KINDS = {
    "r64": list(enumerate(R64)),
    "r32": list(enumerate(R32)),
    "r8": list(enumerate(R8)),
    "xmm": [(i, f"xmm{i}") for i in range(16)],
    "index": [(i, name) for i, name in enumerate(R64) if name != "rsp"],
    "scale": numbers(1, 2, 4, 8),
    "offset": numbers(0, 127, -128, 128, -129, sign="+"),
    "offset8": numbers(0, 127, -128, sign="+"),
    "offset32": numbers(128, -129, sign="+"),
    "i8": numbers(0, 127, -128),
    "i32": numbers(0, 127, -128, 128, -129, 2**31 - 1, -(2**31)),
    "i64": numbers(0, -1, 2**31, 2**63 - 1, -(2**63)),
    "u16": numbers(8, 0x1000),
    "shift": numbers(1, 2, 63),
    "condition": list(enumerate(CONDITIONS)),
    "arithmetic": list(enumerate(ARITHMETIC)),
    "unary": [(2, "not"), (3, "neg"), (4, "mul"), (5, "imul"), (6, "div"), (7, "idiv")],
}

MACROS = {
    name: (params.split(", ") if params else [], asm)
    for asm, name, params in re.findall(
        r"/\* @asm: (.*) \*/\n#define (\w+)\((.*?)\)",
        Path("src/x64/iencoding.h").read_text(),
    )
}

EMIT = """
MachineCode *emit_{name}(MachineCode *code, CompilerState *state{params}) {{
  {name}({args});
  return code;
}}
"""


@pytest.fixture(scope="module")
def emitters(compile_c):
    source = '#include "codegen.h"\n#include "vcompiler.h"\n#include "iencoding.h"\n'
    for name, (params, _) in MACROS.items():
        source += EMIT.format(
            name=name,
            params="".join(f", long {param}" for param in params),
            args=", ".join(params),
        )
    return compile_c(source)


def emit(emitters, name, values):
    code = ctypes.create_string_buffer(64)
    state = ctypes.create_string_buffer(4096)
    function = emitters[f"emit_{name}"]
    function.restype = ctypes.c_void_p
    end = function(code, state, *map(ctypes.c_long, values))
    return code.raw[: end - ctypes.addressof(code)]


def disassemble(directory, cases):
    """Assemble each case, and return what objdump says it is."""
    source = ".intel_syntax noprefix\n"
    source += "".join(f"case{i}: {case}\n" for i, case in enumerate(cases))
    subprocess.run(["as", "-o", directory / "o"], input=source, text=True, check=True)
    command = ["objdump", "-d", "-M", "intel", "--no-show-raw-insn", directory / "o"]
    output = subprocess.run(command, capture_output=True, text=True, check=True).stdout
    # different ways to write the same instruction
    output = output.replace("+0x0]", "]").replace("rex.W nop", "nop")
    return [
        re.findall(r"^ +\w+:\t(.*?) *$", case, re.MULTILINE)
        for case in output.split("<case")[1:]
    ]


@pytest.mark.parametrize("name", MACROS)
def test_encoding(name, emitters, tmp_path):
    params, asm = MACROS[name]
    kinds = dict(re.findall(r"{(\w+):?(\w*)}", asm))
    written, expected = [], []
    for case in itertools.product(*(KINDS[kinds[param] or "r64"] for param in params)):
        texts = {param: text for param, (_, text) in zip(params, case)}
        expected.append(re.sub(r"{(\w+):?\w*}", lambda match: texts[match[1]], asm))
        code = emit(emitters, name, [value for value, _ in case])
        written.append(".byte " + ", ".join(map(str, code)))

    wrong = [
        f"{text}: got {'; '.join(got)}"
        for text, want, got in zip(
            expected, disassemble(tmp_path, expected), disassemble(tmp_path, written)
        )
        if got != want
    ]
    assert wrong == []
