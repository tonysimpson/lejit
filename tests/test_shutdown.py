import os
import subprocess
import sys

SCRIPT = """
import os

import lejit

class Last:
    def method(self):
        pass

    def __del__(self):
        a = 1

# Python keeps this until after it has cleared every module
os.register_at_fork(before=Last().method)
"""


def test_functions_called_during_shutdown():
    # the debug allocator overwrites freed memory, so using any is sure to crash
    process = subprocess.run(
        [sys.executable, "-c", SCRIPT],
        env={**os.environ, "PYTHONMALLOC": "debug"},
        stderr=subprocess.PIPE,
        text=True,
        timeout=30,
    )
    assert process.returncode == 0, process.stderr
