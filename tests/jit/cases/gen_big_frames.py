# A generator body's machine frame on its own stack segment (segments.h)
# is bounded by the compiler: a body whose frame would outgrow the segment
# goes on in ceval (pycompiler.c:seg_frame_bounded). Each body here is
# stepped while another generator is paused on the segment next to its
# own, so a frame that ran past its segment would overwrite the other's.
# The bodies hold many locals, each a tuple of new ints (virtual values
# that all become real when the body goes on in ceval, which without the
# bound ran past the segment), many plain ints that fit, a call with many
# arguments, and inlined calls.


def _body(name, nlocals, width):
    lines = ['def %s(a):' % name]
    for i in range(nlocals):
        items = ', '.join('a * %d + %d' % (i, j) for j in range(width))
        lines.append('    x%d = (%s,)' % (i, items) if width > 1 else
                     '    x%d = a + %d' % (i, i))
    lines.extend(['    yield a'] * 6)
    last = 'x%d[%d]' if width > 1 else 'x%d'
    lines.append('    yield ' + ' + '.join(
        last % ((i, width - 1) if width > 1 else (i,))
        for i in range(nlocals)))
    return '\n'.join(lines)


def _wide(*args):
    return sum(args)


def _pair(a, b):
    return a * 3 + b


def _calls_body(name, nargs):
    lines = ['def %s(a):' % name]
    for i in range(nargs):
        lines.append('    v%d = _pair(a, %d)' % (i, i))
    lines.extend(['    yield a'] * 6)
    lines.append('    yield _wide(%s)' % ', '.join(
        'v%d' % i for i in range(nargs)))
    return '\n'.join(lines)


_NS = {'_wide': _wide, '_pair': _pair}
exec(_body('tuples', 900, 3), _NS)
exec(_body('ints', 400, 1), _NS)
exec(_calls_body('wide_call', 300), _NS)


def _outer(a):
    s = a
    for i in range(3):
        s += i
        yield s
        yield s + 1
        yield s + 2
        yield s + 3
        yield s + 4
        yield s + 5


def _nested(gen, a):
    out = []
    for x in _outer(a):
        for y in gen(a + x):
            out.append(y)
        out.append(x)
    return out


def tuple_locals(a):
    return _nested(_NS['tuples'], a)


def int_locals(a):
    return _nested(_NS['ints'], a)


def many_arguments(a):
    return _nested(_NS['wide_call'], a)


CASES = [
    ('tuple_locals', [(k,) for k in range(4)], {}),
    ('int_locals', [(k,) for k in range(4)], {}),
    ('many_arguments', [(k,) for k in range(4)], {}),
]
