"""LeJIT's own: what its standins are made with."""
import dis

from . import _core

def _self_attributes(ns):
    """The names a class's methods store on self, as 3.13+ lists them in
    __static_attributes__."""
    names = set(ns.get('__static_attributes__', ()))
    for f in ns.values():
        code = getattr(f, '__code__', None)
        if code is None or not code.co_varnames:
            continue
        before = None
        for ins in dis.get_instructions(code):
            if ins.opname == 'STORE_ATTR' and before == code.co_varnames[0]:
                names.add(ins.argval)
            before = ins.argval if ins.opname.startswith('LOAD_FAST') else None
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
