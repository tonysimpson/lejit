# lejson (tests/jit/capi/lejson.c), a json.loads written with LeJIT's
# experimental C API: its results against json.loads on the json_loads
# benchmark's data, edge cases, many objects of a site with keys in
# different orders and more keys than a site's shared keys take, and bad
# inputs (the same exception, message and position, from loads and from
# scan, which builds nothing). The plain run takes
# lejson's CPython path, the LeJIT run its compact one, read by compiled
# code.
import json
import math
from capi_lib import lejson

DICT = {
    'ads_flags': 0, 'age': 18, 'bulletin_count': 0, 'comment_count': 0,
    'country': 'BR', 'encrypted_id': 'G9urXXAJwjE', 'favorite_count': 9,
    'first_name': '', 'flags': 412317970704, 'friend_count': 0,
    'gender': 'm', 'gender_for_display': 'Male', 'id': 302935349,
    'is_custom_profile_icon': 0, 'last_name': '', 'locale_preference':
    'pt_BR', 'member': 0, 'tags': ['a', 'b', 'c', 'd', 'e', 'f', 'g'],
    'profile_foo_id': 827119638, 'secure_encrypted_id':
    'Z_xxx2dYx3t4YAdnmfgyKw', 'session_number': 2, 'signup_id':
    '201-19225-223', 'status': 'A', 'theme': 1, 'time_created': 1225237014,
    'time_updated': 1233134493, 'unread_message_count': 0, 'user_group':
    '0', 'username': 'collinwinter', 'play_count': 9, 'view_count': 7,
    'zip': ''}
TUPLE = ([265867233, 265868503, 265252341, 265243910, 265879514, 266219766,
          266021701, 265843726, 265592821, 265246784, 265853180, 45526486,
          265463699, 265848143, 265863062, 265392591, 265877490, 265823665,
          265828884, 265753032], 60)
EDGE = [0, -0.0, 1.5, -12, 10 ** 30, 1e300, 1e-7, float('inf'), -float('inf'),
        '', 'plain', 'q"b\\s/', 'tab\tnl\nctl\x01\x1f', 'ą€', '\U0001f600',
        {'1': 2, 'x': None, 'é\n': [True, False]}, [[], {}, [[1]]],
        {'k': {'n': [1, 2.0, None, True, 'é']}}, [1, 2.5, 'mixed', 3]]
TEXTS = [' [1 , 2 ]\n', '{"a" : 1 , "b":[ ]}', '"\\ud83d\\ude00"',
         '"\\ud83dx"', '"\\u00e9\\n\\/"', '-0', '0.5e-3', '1E+2',
         '12345678901234567890123', '[NaN, Infinity, -Infinity]', '{}',
         '[]', '"é"', '{"a": 1, "a": 2, "b": 3}', '{"\\u0061b": 1, "x": "\\"q"}',
         '[1.0, 2, 3.5e10, -1e-3]', '999999999999999999', '-999999999999999999']
BAD = ['', '[1 2]', '{"a" 1}', '{a:1}', '"abc', '"a\\x"', '"\\u12"', '"a\x01"',
       '01', '-', '-x', '1.', '1e', 'nul', '[1] x', '[', '{', '{"a":', '[1,',
       'tru', '"\\', '{"a":\x01 1}', '[1,\x01 2]', '{"a" \x01: 1}',
       '{"a":1 \x01}', '[1, 2] {']


def same(a, b):
    if isinstance(a, float) and isinstance(b, float) and math.isnan(a):
        return math.isnan(b)
    if type(a) is not type(b):
        return False
    if isinstance(a, dict):
        return list(a) == list(b) and all(same(a[k], b[k]) for k in a)
    if isinstance(a, list):
        return len(a) == len(b) and all(same(x, y) for x, y in zip(a, b))
    return a == b


def benchmark_data(n):
    texts = [json.dumps(DICT), json.dumps(TUPLE),
             json.dumps([dict(DICT, id=i, theme=i * 0.5) for i in range(3)])]
    out = []
    for i in range(n):
        for t in texts:
            out.append(same(lejson.loads(t), json.loads(t)))
    d = lejson.loads(texts[0])
    t = lejson.loads(texts[1])
    g = lejson.loads(texts[2])
    total = d['id'] + d['age'] + len(d['tags']) + t[0][3] + t[1]
    for row in g:
        total += row['id'] + row['theme'] + row['flags']
    return all(out), total, d, t, g


def edges():
    out = []
    for obj in EDGE:
        t = json.dumps(obj)
        r = lejson.loads(t)
        out.append((same(r, json.loads(t)), r))
    for t in TEXTS:
        r = lejson.loads(t)
        out.append((same(r, json.loads(t)), repr(r)))
    return out


def shapes(n):
    # one site, objects with their keys in several orders, and with more
    # keys between them than a site's shared keys take
    texts = []
    for i in range(n):
        keys = ['k%d' % ((i * 7 + j) % 13) for j in range(i % 5 + 1)]
        texts.append('{' + ', '.join('"%s": %d' % (k, j)
                                      for j, k in enumerate(keys)) + '}')
    texts.append('{' + ', '.join('"wide%d": %d' % (j, j)
                                 for j in range(300)) + '}')
    out = []
    total = 0
    for t in texts * 2:
        r = lejson.loads(t)
        out.append(same(r, json.loads(t)))
        for k in r:
            total += r[k]
    return all(out), total, [list(lejson.loads(t)) for t in texts[:5]]


def errors():
    out = []
    for t in BAD:
        got = want = None
        try:
            lejson.loads(t)
        except Exception as e:
            got = (type(e).__name__, str(e))
        try:
            json.loads(t)
        except Exception as e:
            want = (type(e).__name__, str(e))
        try:
            lejson.scan(t)
            scanned = None
        except Exception as e:
            scanned = (type(e).__name__, str(e))
        out.append((got == want == scanned, got))
    return out


def walk(o):
    t = type(o)
    if t is dict:
        return sum(walk(o[k]) for k in o)
    if t is list:
        return sum(walk(x) for x in o)
    if t is str:
        return len(o)
    if t is int:
        return o
    return {float: 1, bool: 2}.get(t, 0)


def walks(n):
    # lejson.walk reads loads' results (blocks under LeJIT), json.loads'
    # (real) and values made in Python through the block readers
    texts = [json.dumps(DICT), json.dumps(TUPLE),
             json.dumps([dict(DICT, id=i, theme=i * 0.5) for i in range(3)])]
    texts += [json.dumps(o) for o in EDGE if o != 10 ** 30]
    out = []
    for i in range(n):
        for t in texts:
            want = walk(json.loads(t))
            out.append(lejson.walk(lejson.loads(t)) == want ==
                       lejson.walk(json.loads(t)))
    made = {'a': [1, 2.5, 'xy', None, True], 'b': {'c': -4}}
    out.append(lejson.walk(made) == walk(made))
    try:
        lejson.walk({'a': (1,)})
    except TypeError as e:
        out.append(str(e))
    try:
        lejson.walk([10 ** 30])
    except OverflowError:
        out.append('overflow')
    return all(x is True for x in out[:-2]), out[-2:], lejson.walk(3), \
        lejson.walk(2.5)


CASES = [
    ('benchmark_data', [(1,), (20,)], {}),
    ('edges', [()], {}),
    ('shapes', [(40,)], {}),
    ('errors', [()], {}),
    ('walks', [(1,), (10,)], {}),
]
