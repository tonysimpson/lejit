import subprocess
import sys
from pathlib import Path

SCRIPT = """
import ctypes
import sys

import lejit

def add(caller, a, b, c, d, e):
    # enough values to fill every register
    a, b, c, d, e = a + 1, b + 1, c + 1, d + 1, e + 1
    return caller + caller, a + b + c + d + e

new_caller = ctypes.PyDLL(sys.argv[1]).new_caller
new_caller.restype = ctypes.py_object
for _ in range(3):
    found, total = add(new_caller(), 1, 2, 3, 4, 5)
assert add.__code__ in lejit.co_to_entry_point
print(found, total)
"""


def test_frame_pointer_leads_out_of_compiled_code(compile_c):
    library = compile_c(Path("tests/frame_pointer.c").read_text())
    command = [sys.executable, "-c", SCRIPT, library._name]
    process = subprocess.run(command, capture_output=True, text=True, timeout=30)
    assert process.returncode == 0, process.stderr
    found, total = process.stdout.split()
    assert found.startswith("lejit.")
    assert total == "20"
