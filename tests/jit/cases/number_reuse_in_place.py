# A float or a one-digit int stored over a real one of the same exact type
# and count 1 (a list item, a __slots__ member, an instance attribute, a
# dict value under a get then store of one str key) may be written into
# the old one in place, so id() stays the same where CPython's changes:
# ids aren't compared here. Anything else holding the old number (a local,
# a container, a closure, a frame, an argument, a loop variable) must keep
# its value; constants, cached small ints, subclasses and other types are
# never written, and a new small int is the cached one; a finaliser of the
# value replaced runs as CPython runs it and sees the new value.
import copy
import gc
import sys


def real_floats(n):
    """a real list of n floats each only it holds"""
    return list(map(float, range(n)))


def list_items(n):
    v = real_floats(3)
    for i in range(n):
        v[0] -= 0.5
        v[1] = v[1] * 1.5 + i
        v[2] += v[0]
    return v


def list_item_once_more(n):
    # every item replaced by its own new value, the list read between
    v = real_floats(n)
    total = 0.0
    for i in range(len(v)):
        v[i] = v[i] * 2.0 + 0.25
        total += v[i]
    return v, total


def alias_local(n):
    v = real_floats(2)
    kept = []
    for i in range(n):
        a = v[0]
        v[0] -= 0.5
        kept.append(a)
    return v, kept


def alias_container(n):
    v = real_floats(2)
    other = [v[0]]
    pair = (v[1],)
    for i in range(n):
        v[0] += 1.25
        v[1] += 2.5
    return v, other, pair


def alias_closure(n):
    v = real_floats(2)
    x = v[0]

    def read():
        return x
    for i in range(n):
        v[0] -= 0.75
    return v, read()


def alias_frame(n):
    v = real_floats(2)
    y = v[1]
    seen = sys._getframe().f_locals
    for i in range(n):
        v[1] *= 3.0
    return v, seen['y'], y


def _callee(a, v):
    v[0] = v[0] - 1.0
    return a


def alias_argument(n):
    v = real_floats(2)
    out = []
    for i in range(n):
        out.append(_callee(v[0], v))
    return v, out


def alias_loop_variable(n):
    v = real_floats(4)
    seen = []
    for x in v:
        v[0] = v[0] + 10.0
        seen.append(x)
    return v, seen


def constant_untouched(n):
    v = [None, 1.5, 2.5]
    del v[0]
    for i in range(n):
        v[0] -= 0.5
        v[1] *= 2.0
    return v, 1.5, 2.5


def ints_untouched(n):
    v = list(range(3))
    for i in range(n):
        v[0] -= 0.5
        v[1] = v[1] * 0.5
    return v, 0, 1, int('1') + 0


class F(float):
    pass


def subclass_not_reused(n):
    f = F(2.5)
    v = [f, F(3.5)]
    for i in range(n):
        v[0] -= 1.0
        v[1] = v[1] + 0.0
    return v, [type(x).__name__ for x in v], f, type(f).__name__


ORDER = []


class Handle:
    def __init__(self, v):
        self.v = v

    def __del__(self):
        ORDER.append(('del', self.v[0]))


def finaliser_sees_new(n):
    del ORDER[:]
    v = real_floats(1)
    for i in range(n):
        v[0] = Handle(v)
        v[0] = i * 0.5 + 0.25
        ORDER.append(('stored', v[0]))
    gc.collect()
    return ORDER[:]


def weakref_refused():
    import weakref
    v = real_floats(1)
    v[0] *= 2.0
    try:
        weakref.ref(v[0])
    except TypeError as e:
        return 'refused', v[0]
    return 'made', v[0]


class S:
    __slots__ = ('x', 'y')


class P:
    pass


def _real_p(x, with_dict):
    # made by C (copy), so real; its __dict__ asked for or not
    p = copy.copy(P())
    p.x = x
    p.y = -x
    if with_dict:
        p.__dict__
    return p


def slot_members(n):
    s = copy.copy(S())
    s.x = float(n)
    s.y = 1
    keep = s.x
    for i in range(n):
        s.x -= 0.5
        s.y = s.y * 1.5
    return s.x, s.y, keep


def slot_member_unset(n):
    s = S()
    s.x = 0.5 + n
    out = []
    for i in range(n):
        try:
            del s.y
        except AttributeError:
            pass
        s.y = s.x * 2.0
        out.append(s.y)
    return out


def attributes(n, with_dict):
    p = _real_p(float(n), with_dict)
    keep = p.y
    for i in range(n):
        p.x -= 0.25
        p.y = p.y * 2.0
        p.z = p.x + 1.0
    return p.x, p.y, p.z, keep


def attribute_new_each(n):
    out = []
    for i in range(n):
        p = _real_p(float(i), False)
        p.w = p.x * 3.0
        out.append(p.w)
    return out


def dict_values(n):
    d = dict.fromkeys(['a', 'b', 'c'], 0)
    d['a'] = float(n)
    d['b'] = float(n) + 0.5
    keep = d['b']
    for i in range(n):
        d['a'] += 1.5
        d['b'] = d['b'] * 0.5
        d['c'] = d['c'] - 1.0
    return d, keep


def dict_value_shared(n):
    d = {'a': float(n)}
    other = [d['a']]
    for i in range(n):
        d['a'] -= 0.25
    return d, other


def real_ints(n, start):
    """a real list of n ints past the small-int cache, each only it holds"""
    return list(map(int, range(start, start + n)))


def int_list_items(n):
    v = real_ints(3, 5000)
    for i in range(n):
        v[0] += 3
        v[1] = v[1] * 2 - i
        v[2] -= v[0]
    return v


def int_alias(n):
    v = real_ints(3, 7000)
    a = v[0]
    other = [v[1]]

    def read():
        return a
    kept = []
    for i in range(n):
        kept.append(v[2])
        v[0] += 1
        v[1] -= 1
        v[2] += 7
    return v, a, other, read(), kept


def int_small_cached(n):
    # down into the cache and up out of it: a new small value is the
    # cached object, and the cached objects keep their values
    v = real_ints(2, 2000 + n)
    seen = []
    for i in range(2000 + 2 * n):
        v[0] -= 1
        if -6 <= v[0] <= 1030:
            seen.append(v[0] is int(str(v[0])))
    for i in range(1100):
        v[1] = v[1] - 2000 - n if i == 0 else v[1] + 1
    return v, all(seen), len(seen), 5 + 0, 300 + 1, 1000 + 1


def int_constant_untouched(n):
    v = [None, 70000, -70000]
    del v[0]
    for i in range(n):
        v[0] += 1
        v[1] -= 1
    return v, 70000, -70000


def int_digits(n):
    # past one digit and back, and two digits stored over
    v = real_ints(2, 2 ** 30 - 3)
    v[1] = 2 ** 31 + n
    out = []
    for i in range(6):
        v[0] += 1
        v[1] -= 2 ** 30
        out.append((v[0], v[1]))
    for i in range(6):
        v[0] -= 1
        out.append(v[0])
    return out


def int_signs(n):
    v = real_ints(1, 3000)
    out = []
    for i in range(6000 + n):
        v[0] -= 1
        if v[0] % 997 == 0:
            out.append(v[0])
    return v, out


class I(int):
    pass


def int_subclass_not_reused(n):
    i0 = I(5000)
    v = [i0, True, False]
    for i in range(n):
        v[0] += 1
        v[1] += 1
        v[2] = v[2] - 0
    return v, [type(x).__name__ for x in v], i0, type(i0).__name__, True


def int_slots_attributes_dicts(n):
    s = copy.copy(S())
    s.x = 4000 + n
    p = _real_p(float(n), False)
    p.c = 4000 + n
    d = dict.fromkeys(['a', 'b'], 0)
    d['a'] = 4000 + n
    keep = (s.x, p.c, d['a'])
    for i in range(n):
        s.x += 2
        p.c -= 2
        d['a'] += 5
        d['b'] = d['b'] + 3000
    return s.x, p.c, d, keep


CASES = [
    ('list_items', [(1,), (5,), (50,)], {}),
    ('list_item_once_more', [(1,), (20,)], {}),
    ('alias_local', [(1,), (6,)], {}),
    ('alias_container', [(1,), (6,)], {}),
    ('alias_closure', [(1,), (6,)], {}),
    ('alias_frame', [(1,), (6,)], {}),
    ('alias_argument', [(1,), (6,)], {}),
    ('alias_loop_variable', [(1,)], {}),
    ('constant_untouched', [(1,), (6,)], {}),
    ('ints_untouched', [(1,), (6,)], {}),
    ('subclass_not_reused', [(1,), (6,)], {}),
    ('finaliser_sees_new', [(1,), (6,)], {}),
    ('weakref_refused', [()], {}),
    ('slot_members', [(1,), (6,)], {}),
    ('slot_member_unset', [(1,), (6,)], {}),
    ('attributes', [(1, False), (6, False), (1, True), (6, True)], {}),
    ('attribute_new_each', [(1,), (6,)], {}),
    ('dict_values', [(1,), (6,)], {}),
    ('dict_value_shared', [(1,), (6,)], {}),
    ('int_list_items', [(1,), (5,), (50,)], {}),
    ('int_alias', [(1,), (6,)], {}),
    ('int_small_cached', [(1,), (6,)], {}),
    ('int_constant_untouched', [(1,), (6,)], {}),
    ('int_digits', [(1,)], {}),
    ('int_signs', [(1,)], {}),
    ('int_subclass_not_reused', [(1,), (6,)], {}),
    ('int_slots_attributes_dicts', [(1,), (6,)], {}),
]
