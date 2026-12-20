"""Shows the machine code that LeJIT writes for a Python function.

    python tools/show_code.py FUNCTION SCRIPT

SCRIPT has to import lejit and call the function. This needs the trace build
(make test-trace) and pointbreak (pip install pointbreak).
"""

import linecache
import os
import sys
from collections import namedtuple

import pointbreak
from intervaltree import IntervalTree

TRACE_BUILD = "build/trace/lib"

# names are None for code that isn't for one Python instruction
Source = namedtuple("Source", "filename function line position")


def run(script):
    """Run the script to its end, and return the debugger and the code written."""
    environment = dict(os.environ, PYTHONPATH=TRACE_BUILD)
    debugger = pointbreak.create_debugger(
        f"{sys.executable} {script}", environment=environment
    )
    written = IntervalTree()

    def code_written(debugger):
        registers = debugger.registers
        begin, end = registers.rdi, registers.rsi
        if begin < end:
            source = Source(
                read_name(debugger, registers.rdx),
                read_name(debugger, registers.rcx),
                registers.r8 & 0xFFFFFFFF,
                registers.r9 & 0xFFFFFFFF,
            )
            written.chop(begin, end)  # buffers can be used again
            written[begin:end] = source
        return True

    def python_exits(debugger):
        debugger.raise_event("FINISHED")
        return True

    debugger.add_breakpoint("le_trace_code", code_written)
    debugger.add_breakpoint("Py_FinalizeEx", python_exits)
    while debugger.next_event().name != "FINISHED":
        pass
    return debugger, written


def read_name(debugger, address):
    return debugger.read_string(address) if address else None


def show(debugger, written, function):
    end = source = None
    for piece in sorted(written):
        if piece.data.function is None and piece.begin == end:
            pass  # goes with the code before it
        elif piece.data.function != function:
            continue
        elif piece.data != source or piece.begin != end:
            source = piece.data
            text = linecache.getline(source.filename, source.line).strip()
            print(f"\nline {source.line}, bytecode {source.position}:  {text}")
        end = piece.end
        for instruction in read_instructions(debugger, piece.begin, piece.end):
            text = f"{instruction.mnemonic} {instruction.operands}"
            comment = describe(debugger, written, instruction.target)
            print(f"  {instruction.address:x}  {text}{comment}")


def read_instructions(debugger, begin, end):
    """The instructions, without the data that LeJIT keeps after some jumps."""
    address = begin
    targets = set()
    while address is not None and address < end:
        for instruction in debugger.disassemble(address, end - address):
            yield instruction
            targets.add(instruction.target)
            address = instruction.address + instruction.size
            if instruction.mnemonic in ("jmp", "ret"):
                # go on from the next place that something jumps to
                later = [t for t in targets if t is not None and address <= t < end]
                address = min(later, default=None)
                break
        else:
            address = None


def describe(debugger, written, address):
    if address is None:
        return ""
    for piece in written[address]:
        return f"    ; line {piece.data.line}"
    return f"    ; {debugger.address_to_description(address)}"


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    show(*run(sys.argv[2]), sys.argv[1])
