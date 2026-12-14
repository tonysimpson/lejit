"""LeJIT's own: what its standins are made with."""
import opcode

from . import _core

# the loads of one local (3.13+ pairs two in one instruction, which
# __static_attributes__ covers there)
_LOAD_FAST = ('LOAD_FAST', 'LOAD_FAST_CHECK', 'LOAD_FAST_BORROW',
              'LOAD_FAST_AND_CLEAR')


def _self_attributes(ns):
    """The names a class's methods store on self, as 3.13+ lists them in
    __static_attributes__. The bytecode is read with opcode, not dis: dis's
    imports leave classes in reference cycles for the user's next
    gc.collect()."""
    names = set(ns.get('__static_attributes__', ()))
    for f in ns.values():
        code = getattr(f, '__code__', None)
        if code is None or not code.co_varnames:
            continue
        raw = code.co_code
        self_on_top = False
        extended = 0
        for i in range(0, len(raw), 2):
            op, arg = raw[i], raw[i + 1] | extended
            if op == opcode.EXTENDED_ARG:
                extended = arg << 8
                continue
            extended = 0
            name = opcode.opname[op]
            if name == 'STORE_ATTR' and self_on_top:
                names.add(code.co_names[arg])
            # self is local 0; a cache entry is no instruction
            if name != 'CACHE':
                self_on_top = name in _LOAD_FAST and arg == 0
    return sorted(names)


# the classes a standin class was rebuilt from, held for good: each is in
# reference cycles, which dropping it would leave to the user's next
# gc.collect()
_rebuilt = []

# made real by a standin's own code, never forwarded
_OWN = ('__new__', '__init__', '__doc__', '__getattribute__')


def standin(builtin, polymorphic_limit=None, keywords=True):
    """Compiled code calls what this decorates in place of 'builtin'.
    Without 'keywords', a call with keywords is the builtin's own, as the
    standin would pass it on.

    A class mirrors the builtin: its name, its __class__, and each method
    of the builtin it doesn't define, which makes the object real first.
    Its __real__ gives the builtin's own object in the same state, for code
    that needs that. Every standin is in lejit/_standins.py. Its code has
    no polymorphism cap; a limit isn't built yet."""
    if polymorphic_limit is not None:
        raise NotImplementedError('lejit: a standin\'s polymorphic_limit')

    def register(f):
        if isinstance(f, type):
            from ._standins import _forward
            ns = dict(f.__dict__)
            ns.pop('__dict__', None)
            ns.pop('__weakref__', None)
            ns['__module__'] = builtin.__module__
            ns['__qualname__'] = builtin.__qualname__
            ns['__class__'] = property(lambda self: builtin)
            for name, v in vars(builtin).items():
                if name not in ns and name not in _OWN and callable(v):
                    ns[name] = _forward(name)
            code = ns['__init__'].__code__
            names = _self_attributes(ns)
            _rebuilt.append(f)
            f = type(builtin.__name__, f.__bases__, ns)
            # the class's shared keys hold every name from the start, so
            # that an instance compiled code makes keeps a slot for each
            scratch = object.__new__(f)
            for name in names:
                setattr(scratch, name, None)
        else:
            code = f.__code__
        _core._standin(builtin, f, code.co_filename, keywords)
        return f
    return register
