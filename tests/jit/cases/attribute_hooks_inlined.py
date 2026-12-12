# Python __setattr__, __delattr__, __getattr__ and __getattribute__ small
# enough to be inlined into the attribute instruction that calls them: a
# store or delete drops the hook's result, a load (and a method load)
# gets it. A hook that raises, one that stores another attribute on self
# (running itself again), and one that looks at the frames out of it must
# be seen as in CPython: results, exceptions with their AttributeError
# context, tracebacks and frames.
import sys


class Checked:
    def __setattr__(self, name, value):
        if name == 'bad':
            raise AttributeError(name)
        if name == 'boom':
            raise KeyError(name)
        object.__setattr__(self, name, value)

    def __delattr__(self, name):
        if name == 'keep':
            raise AttributeError('kept: ' + name)
        object.__delattr__(self, name)


def _tb_lines(e):
    out = []
    tb = e.__traceback__
    while tb is not None:
        out.append((tb.tb_frame.f_code.co_name,
                    tb.tb_lineno - tb.tb_frame.f_code.co_firstlineno))
        tb = tb.tb_next
    return out


def setattr_raises(n):
    out = []
    for i in range(n):
        s = Checked()
        s.a = i
        try:
            s.bad = i
        except AttributeError as e:
            out.append(('attr', e.args, _tb_lines(e)))
        try:
            s.boom = i
        except KeyError as e:
            out.append(('key', e.args, _tb_lines(e)))
        out.append((s.a, sorted(s.__dict__)))
    return out


def delattr_calls(n):
    out = []
    for i in range(n):
        s = Checked()
        s.a = i
        s.keep = i
        del s.a
        try:
            del s.keep
        except AttributeError as e:
            out.append(('attr', e.args, _tb_lines(e)))
        try:
            del s.a
        except AttributeError as e:
            out.append(('missing', str(e)))
        out.append(sorted(s.__dict__))
    return out


class Mirrored:
    # storing x stores its double as y, through __setattr__ again
    def __setattr__(self, name, value):
        object.__setattr__(self, name, value)
        if name == 'x':
            self.y = value * 2


def setattr_recurses(n):
    out = []
    for i in range(n):
        m = Mirrored()
        m.x = i
        m.z = -i
        out.append((m.x, m.y, m.z))
    return out


class Defaulted:
    def __getattr__(self, name):
        if name.startswith('no'):
            raise AttributeError(name)
        if name == 'boom':
            raise KeyError(name)
        if name == 'method':
            return len
        return name * 2


def _context(e, x):
    # the object and the name PyObject_GetAttr gives an AttributeError,
    # where it does
    return getattr(e, 'name', None), getattr(e, 'obj', None) is x


def getattr_inlined(n):
    out = []
    for i in range(n):
        d = Defaulted()
        d.a = i
        out.append((d.a, d.ab, d.method('xyz')))
        try:
            d.nope
        except AttributeError as e:
            out.append(('attr', e.args, _context(e, d), _tb_lines(e)))
        try:
            d.boom
        except KeyError as e:
            out.append(('key', e.args, _tb_lines(e)))
    return out


class Guarded:
    def __init__(self, a):
        self.a = a

    def __getattribute__(self, name):
        if name == 'hidden':
            raise AttributeError(name)
        if name == 'method':
            return abs
        return object.__getattribute__(self, name)


def getattribute_inlined(n):
    out = []
    for i in range(n):
        g = Guarded(i)
        out.append((g.a, g.method(-i)))
        try:
            g.hidden
        except AttributeError as e:
            out.append(('attr', e.args, _tb_lines(e)))
        try:
            g.absent
        except AttributeError as e:
            out.append(('absent', str(e)))
    return out


def _frames():
    f = sys._getframe(1)
    out = []
    while f is not None and f.f_code.co_name != '<module>':
        out.append((f.f_code.co_name,
                    f.f_lineno - f.f_code.co_firstlineno,
                    sorted(k for k in f.f_locals if not k.startswith('_'))))
        f = f.f_back
    return out[:3]


class Watched:
    seen = []

    def __setattr__(self, name, value):
        Watched.seen.append(('set', name, _frames()))
        object.__setattr__(self, name, value)

    def __getattr__(self, name):
        Watched.seen.append(('get', name, _frames()))
        return name

    def __delattr__(self, name):
        Watched.seen.append(('del', name, _frames()))
        object.__delattr__(self, name)


def hooks_see_frames(n):
    Watched.seen = []
    for i in range(n):
        w = Watched()
        w.a = i
        b = w.b
        del w.a
    return Watched.seen, b


class Frame:
    def __getattribute__(self, name):
        return sys._getframe(1).f_code.co_name, name


def getattribute_frame(n):
    out = []
    for i in range(n):
        out.append(Frame().x)
    return out


CASES = [
    ('setattr_raises', [(4,)], {}),
    ('delattr_calls', [(4,)], {}),
    ('setattr_recurses', [(4,)], {}),
    ('getattr_inlined', [(4,)], {}),
    ('getattribute_inlined', [(4,)], {}),
    ('hooks_see_frames', [(3,)], {}),
    ('getattribute_frame', [(3,)], {}),
]
