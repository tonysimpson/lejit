# The extensions the capi cases call, written with LeJIT's experimental C
# API (src/include/lejit_capi.h): tests/jit/capi/capitest.c and lejson.c,
# built once per interpreter and source into build/capi-cases/ by the C
# compiler CPython was built with, so they need no setuptools. Beside them,
# for capi_found.py: capitest as a package's submodule (capipkg.capitest),
# as a file whose name isn't the module's (RENAMED), and a file with an
# extension's suffix that isn't one (capibroken).
import hashlib
import os
import shlex
import shutil
import subprocess
import sys
import sysconfig

NAMES = ('capitest', 'lejson')
RENAMED = 'capitest.renamed.v2.so'


def _build():
    root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(
        os.path.abspath(__file__)))))
    sources = os.path.join(root, 'tests', 'jit', 'capi')
    include = os.path.join(root, 'src', 'include')
    key = hashlib.sha1()
    for path in [os.path.join(sources, n + '.c') for n in NAMES] + \
            [os.path.join(include, 'lejit_capi.h'), os.path.abspath(__file__)]:
        with open(path, 'rb') as f:
            key.update(f.read())
    tag = '%s-%s' % (sys.implementation.cache_tag, key.hexdigest()[:12])
    out = os.path.join(root, 'build', 'capi-cases', tag)
    if not os.path.isdir(out):
        tmp = '%s.tmp-%d' % (out, os.getpid())
        os.makedirs(tmp)
        cc = shlex.split(sysconfig.get_config_var('CC') or 'cc')
        suffix = sysconfig.get_config_var('EXT_SUFFIX')
        for name in NAMES:
            subprocess.run(cc + ['-shared', '-fPIC', '-O2', '-I', include,
                                 '-I', sysconfig.get_paths()['include'],
                                 os.path.join(sources, name + '.c'),
                                 '-o', os.path.join(tmp, name + suffix)],
                           check=True)
        built = os.path.join(tmp, 'capitest' + suffix)
        os.makedirs(os.path.join(tmp, 'capipkg'))
        open(os.path.join(tmp, 'capipkg', '__init__.py'), 'w').close()
        shutil.copy(built, os.path.join(tmp, 'capipkg', 'capitest' + suffix))
        shutil.copy(built, os.path.join(tmp, RENAMED))
        with open(os.path.join(tmp, 'capibroken' + suffix), 'w') as f:
            f.write('not a shared object\n')
        try:
            os.rename(tmp, out)
        except OSError:  # another process built it first
            shutil.rmtree(tmp)
    sys.path.insert(0, out)
    return out


# tests/jit/run.py reads every file here for its CASES, with no __file__
if '__file__' in globals():
    OUT = _build()
    import capitest
    import lejson
