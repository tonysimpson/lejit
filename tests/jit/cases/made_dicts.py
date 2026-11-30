# Attributes of an instance whose dict has been made from the values its
# class's shared keys index (obj.__dict__ read or written). On 3.11 and
# 3.12 the values then leave the object for the dict, which may keep
# sharing the class's keys: compiled loads read such a dict's values at
# the name's index in those keys (x64/ipyencoding.c:inline_load_body), as
# CPython's LOAD_ATTR_WITH_HINT does, and anything else goes to the helper.


class Small:
    k = 'class attribute'

    def __init__(self, i):
        self.x = i
        self.y = i + 1

    def meth(self):
        return self.x


def _reads(objs, n):
    out = []
    for i in range(n):
        for o in objs:
            out.append((o.x, o.y, o.k, o.meth(), getattr(o, 'z', None)))
    return out


def made_by_reading(n):
    objs = [Small(i) for i in range(3)]
    for o in objs[1:]:
        o.__dict__
    return _reads(objs, n)


def name_added_through_dict(n):
    # a new name: into the shared keys if they have room, else a dict of
    # its own
    objs = [Small(i) for i in range(3)]
    objs[0].__dict__['z'] = 'z0'
    objs[1].z = 'z1'
    return _reads(objs, n), sorted(objs[0].__dict__)


def values_changed(n):
    objs = [Small(i) for i in range(2)]
    d = objs[0].__dict__
    out = [_reads(objs, n)]
    d['x'] = 'dict x'
    objs[1].__dict__['y'] = 'dict y'
    del d['y']
    out.append(_reads(objs[1:], n))
    try:
        objs[0].y
    except AttributeError as e:
        out.append(str(e))
    return out


class Other:
    def __init__(self):
        self.y = 'other y'
        self.x = 'other x'


def dict_of_other_keys(n):
    # a split dict on another class's keys, where the names sit elsewhere
    objs = [Small(i) for i in range(2)]
    objs[0].__dict__ = Other().__dict__
    return _reads(objs, n)


def keys_grow_after(n):
    objs = [Small(i) for i in range(2)]
    objs[0].__dict__
    later = Small(5)
    for j in range(4):
        setattr(later, 'g%d' % j, j)
    objs[0].__dict__['g2'] = 'made g2'
    out = _reads(objs + [later], n)
    out.append([getattr(o, 'g2', None) for o in objs + [later]])
    return out


class MadeFirst:
    def __init__(self, i):
        self.x = i
        self.y = i + 1
        self.__dict__['z'] = i + 2


def made_before_any_load(n):
    # every instance's dict is made before compiled code reads one
    out = []
    for i in range(n):
        o = MadeFirst(i)
        out.append((o.x, o.y, o.z, getattr(o, 'w', None)))
    return out


CASES = [
    ('made_by_reading', [(3,)], {}),
    ('name_added_through_dict', [(3,)], {}),
    ('values_changed', [(3,)], {}),
    ('dict_of_other_keys', [(3,)], {}),
    ('keys_grow_after', [(3,)], {}),
    ('made_before_any_load', [(4,)], {}),
]
