"""Builds the C extension, pyproject.toml has everything else."""
import json
import os
import platform
import re
import sys
import sysconfig
from glob import glob

from setuptools import Extension, setup
from setuptools.command.build_ext import build_ext

if not sys.platform.startswith("linux") or platform.machine() != "x86_64":
    sys.exit("LeJIT only supports x86-64 Linux")
if sysconfig.get_config_var("Py_GIL_DISABLED"):
    sys.exit("LeJIT doesn't support free-threaded Python")

# LEJIT_DEV_TRACE=1 builds with debugger trace points and extra checks
TRACE = os.environ.get("LEJIT_DEV_TRACE") == "1"

compile_args = [
    "-Wall",
    "-Werror",
    # pyenv turns these errors into warnings, which -Werror doesn't undo
    "-Werror=implicit-function-declaration",
    "-Werror=incompatible-pointer-types",
    "-Werror=int-conversion",
    # only export what we mark with Py_EXPORTED_SYMBOL
    "-fvisibility=hidden",
    # no warnings from Python's own headers, which GCC then treats as system
    # headers, though setuptools also passes them with -I
    "-isystem",
    sysconfig.get_path("include"),
]
link_args = []
if TRACE:
    compile_args += ["-O0", "-g3", "-fno-stack-protector"]
else:
    # link-time optimisation can inline functions from other files
    compile_args += ["-O3", "-flto=auto"]
    link_args += ["-flto=auto"]

# A class whose 300-letter name the messages cut to their width, and an
# attribute name, both put back as format specifiers
PROBE_CLASS = type("Q" * 300, (), {})
PROBE_NAME = "le_probe_name"


def probe(make_error):
    """CPython's message for an error, as a C format string"""
    try:
        make_error()
    except Exception as error:
        message = str(error).replace("%", "%%")
    else:
        sys.exit("a message probe raised nothing")
    kept = len(re.search("Q+", message).group())
    width = "" if kept == 300 else f".{kept}"
    message = re.sub("Q+", f"%{width}s", message)
    return message.replace(PROBE_NAME, "%U")


MESSAGES = {
    # format: the class's name, the attribute's name
    "MESSAGE_NO_ATTRIBUTE": lambda: getattr(PROBE_CLASS(), PROBE_NAME),
    # format: the class's name
    "MESSAGE_NO_LEN": lambda: len(PROBE_CLASS()),
}


class BuildWithMessages(build_ext):
    """Writes messages.h, CPython's messages for errors LeJIT raises itself,
    from the interpreter LeJIT is built for, so that they follow its
    release"""

    def run(self):
        folder = os.path.join(self.build_temp, "generated")
        os.makedirs(folder, exist_ok=True)
        lines = ["/* made by setup.py from the interpreter built for */"]
        for name, make_error in MESSAGES.items():
            lines.append(f"#define {name} {json.dumps(probe(make_error))}")
        text = "\n".join(lines) + "\n"
        path = os.path.join(folder, "messages.h")
        if not os.path.exists(path) or open(path).read() != text:
            with open(path, "w") as header:
                header.write(text)
        for extension in self.extensions:
            extension.include_dirs.append(folder)
            extension.depends.append(path)
        super().run()


setup(
    cmdclass={"build_ext": BuildWithMessages},
    ext_modules=[
        Extension(
            name="lejit",
            sources=sorted(glob("src/**/*.c", recursive=True)),
            depends=["setup.py"] + sorted(glob("src/**/*.h", recursive=True)),
            include_dirs=["src/x64"],
            define_macros=[("LE_TRACE", int(TRACE)), ("ALL_CHECKS", int(TRACE))],
            libraries=["ffi"],
            extra_compile_args=compile_args,
            extra_link_args=link_args,
        )
    ],
)
