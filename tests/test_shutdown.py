import os
import subprocess
import sys

SCRIPT = """
import os

import lejit

def work(a):
    return a + 1

for _ in range(3):
    work(1)
assert lejit.is_compiled(work)

class Last:
    def __del__(self):
        os.write(1, b"work gives %d\\n" % work(1))

# freed while Python clears this module, as it shuts down
last = Last()
"""


def test_compiled_function_called_during_shutdown():
    # Compiled code doesn't run while Python shuts down. This passes without
    # that guard too: nothing yet shows what running it then would break.
    # The debug allocator overwrites freed memory, so using any would crash.
    process = subprocess.run(
        [sys.executable, "-c", SCRIPT],
        env={**os.environ, "PYTHONMALLOC": "debug"},
        capture_output=True,
        text=True,
        timeout=30,
    )
    assert process.returncode == 0, process.stderr
    assert process.stdout == "work gives 2\n"
