"""LeJIT's own: what its standins are made with."""
from . import _core

# made real by a standin's own code, never forwarded
_OWN = ('__new__', '__init__', '__doc__', '__getattribute__')


def standin(builtin, polymorphic_limit=None):
    """Compiled code calls what this decorates in place of 'builtin'.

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
            f = type(builtin.__name__, f.__bases__, ns)
        else:
            code = f.__code__
        _core._standin(builtin, f, code.co_filename)
        return f
    return register
