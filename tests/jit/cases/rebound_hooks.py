# A module attribute or global that a program sets to a bound method for a
# while and then puts back, as sphinx does with docutils' directive and
# role lookups: once the instance is let go, it dies, as plainly, although
# compiled code read the method from the module while it was set.
import gc
import types
import weakref

hooks = types.ModuleType('hooks')
exec('def lookup(x):\n    return x\n', hooks.__dict__)


def lookup(x):
    return x


LOOKUP = lookup
names = globals()


class Domains:
    def __init__(self, n):
        self.n = n

    def lookup(self, x):
        return x + self.n

    def enable(self):
        self.old = hooks.lookup
        hooks.lookup = self.lookup

    def disable(self):
        hooks.lookup = self.old

    def enable_global(self):
        names['LOOKUP'] = self.lookup

    def disable_global(self):
        names['LOOKUP'] = lookup


def use_attribute(k):
    return hooks.lookup(k)


def use_global(k):
    return LOOKUP(k)


def parse(use, k):
    t = 0
    for i in range(k):
        t += use(i)
    return t


def builds(n, use, enable, disable):
    refs = []
    out = []
    for k in range(n):
        d = Domains(k)
        refs.append(weakref.ref(d))
        enable(d)
        out.append(parse(use, 50))
        disable(d)
        del d
        gc.collect()
        out.append(sum(r() is not None for r in refs))
    return out


def module_attribute(n):
    return builds(n, use_attribute, Domains.enable, Domains.disable)


def module_global(n):
    return builds(n, use_global, Domains.enable_global,
                  Domains.disable_global)


CASES = [
    ('module_attribute', [(6,)], {}),
    ('module_global', [(6,)], {}),
]
