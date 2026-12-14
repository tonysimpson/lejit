# Strings grown by += in one buffer that compiled code appends to, which
# crosses calls and returns (pstrbuild.c): the text passed down and given
# back (text = f(x, text)), each call's text returned and appended by its
# caller, recursion, generators, exceptions while a callee appends, kinds
# widening from ASCII to 1, 2 and 4 bytes on either side of a call, a
# build of millions of characters, the text read through a frame or the gc
# while it grows, and passed to C and then appended to again. Each must
# give CPython's text, and its identity where CPython's += gives an operand
# back (s += '' is s; '' += s is s; a callee given the text and returning
# it unchanged gives the caller's object), and an f-string that starts with
# the text a new string. A string made real stays as it was when the buffer
# it came from grows on.
import gc, sys
from not_inlined import not_inlined

WORDS = ['ab', '', 'x', 'caf\xe9', 'Ωμέγα', '日本',
         '\U0001f600\U0001f600', 'plain words here', '"quoted"']
EMPTY = ''
ASCII = ['alpha', 'beta', '', 'gamma', 'delta epsilon', 'z']


@not_inlined
def add_far(text, w):
    text += '<'
    text += w
    text += '>'
    return text


def add_near(text, w):
    text += '['
    text += w
    return text + ']'


@not_inlined
def same_far(text):
    return text


@not_inlined
def plus_empty_far(text):
    text += ''
    return text


def passed(words):
    text = ''
    for w in words:
        text = add_far(text, w)
        text = add_near(text, w)
        text += ', '
    return text, len(text)


def passed_identity(w):
    text = 'start:'
    text += w
    a = same_far(text)
    b = plus_empty_far(text)
    e = ''
    e = plus_empty_far(e)
    return a is text, b is text, e is EMPTY, text


@not_inlined
def item_text(w):
    text = '"'
    text += w
    text += '"'
    return text


@not_inlined
def list_text(words):
    text = '['
    first = True
    for w in words:
        if first:
            first = False
        else:
            text += ', '
        text += item_text(w)
    return text + ']'


def returned(words):
    text = '{'
    for i in range(3):
        text += list_text(words)
        text += ';'
    return text + '}'


@not_inlined
def tree_far(n, text):
    if n == 0:
        text += 'leaf'
        return text
    text += '('
    text = tree_far(n - 1, text)
    text += ' '
    text = tree_far(n - 1, text)
    return text + ')'


@not_inlined
def tree_back(n):
    if n == 0:
        return 'leaf'
    text = '('
    text += tree_back(n - 1)
    text += ' '
    text += tree_back(n - 1)
    return text + ')'


def recursion(n):
    return tree_far(n, ''), tree_back(n), tree_far(n, 'x')


def gen_text(words):
    text = ''
    for w in words:
        text += w
        yield text
        text += '|'
    yield text


def gen_given(text, words):
    for w in words:
        text += w
        got = yield text
        if got:
            text += got
    return text


def generators(words):
    out = list(gen_text(words))
    g = gen_given('<', words)
    seen = [next(g)]
    try:
        while True:
            seen.append(g.send('!'))
    except StopIteration as e:
        seen.append(e.value)
    return out, seen


class Stop(Exception):
    pass


@not_inlined
def add_then_raise(text, w):
    text += w
    text += '#'
    if w:
        raise Stop(text)
    return text


def raised(words):
    text = 'base'
    out = []
    for w in words:
        old = text
        try:
            text = add_then_raise(text, w)
        except Stop as e:
            out.append(('raised', e.args[0]))
            text += '.'
        out.append((old, text))
    try:
        text += 5
    except TypeError as e:
        out.append(str(e))
    return out, text


@not_inlined
def widen_far(text, c):
    text += c
    text += 'a'
    return text


def kinds(n):
    out = []
    for first in ['a', '\xe9', 'Ω', '\U0001f600']:
        text = first
        for c in ['b', '\xe9', 'c', 'Ω', 'd', '\U0001f600', 'e']:
            for i in range(n):
                text += c
                text = widen_far(text, c)
            out.append(text)
    return out


def huge(n):
    # in place under CPython too: nothing else holds the text
    text = ''
    for i in range(n):
        text += 'abcdefgh'
        text += str(i)
        text += item_text('xy')
    return len(text), text[:50], text[-50:]


@not_inlined
def peek_locals():
    return sys._getframe(1).f_locals['text']


@not_inlined
def peek_gc():
    return gc.collect()


def frame_read(words):
    out = []
    text = '-'
    for w in words:
        text += w
        seen = peek_locals()
        # where a str keeps a wchar_t form (up to 3.11), a frame read of
        # 4-byte characters gives a copy: the buffer can't be made shorter
        # in place
        out.append((seen, seen == text, seen is text or max(text) > '\uffff'))
        text += '+'
        out.append((seen, text))
        peek_gc()
        text += w
    return out, text


@not_inlined
def keep_far(out, text):
    out.append(text)
    text += '!'
    return text


def to_c(words):
    out = []
    text = '>'
    for w in words:
        text += w
        h = hash(text)
        u = text.upper()
        d = {text: 1}
        kept = text
        text += 'more'
        text = keep_far(out, text)
        text += w
        out.append((kept, u, h == hash(kept), list(d), kept is list(d)[0]))
    return out, text


def aliases(words):
    out = []
    text = 'a'
    for w in words:
        alias = text
        text += w
        alias += '*'
        both = alias
        alias += w
        out.append((text, alias, both, alias is text))
    return out


def fstrings(words):
    text = ''
    e = ''
    out = []
    for w in words:
        text += w
        text = f'{text}, {w}'
        text = f'{text}{len(w)}:'
        same = f'{text}{e}'
        out.append((same is text, same == text))
        text = f'{text}[{w}]' + '.'
    return out, text


ESCAPES = {'"': '\\"', '\\': '\\\\', '\n': '\\n', '\t': '\\t'}


def enc_escape(c):
    e = ESCAPES.get(c)
    if e is None:
        e = '\\u%04x' % ord(c)
    return e


def enc_str(s, text, before, after, wide):
    text += before
    n = len(s)
    start = 0
    i = 0
    while i < n:
        c = s[i]
        if ']' <= c <= '~' or ' ' <= c <= '[' and c != '"' or (
                wide and c > '~'):
            i += 1
            continue
        text += s[start:i]
        text += enc_escape(c)
        start = i + 1
        i += 1
    text += s[start:] if start else s
    return text + after


def enc_value(o, text, kept, wide, empty):
    t = type(o)
    if t is str:
        if empty:
            text += '"'
            return enc_str(o, text, '', '"', wide)
        return enc_str(o, text, '"', '"', wide)
    if t is int:
        return text + str(o)
    if t is dict:
        if not o:
            return text + '{}'
        text += '{'
        before = '"'
        for key in o:
            text = enc_str(key, text, before, '": ', wide)
            if kept is not None and len(kept) < 40:
                kept.append(text)
            text = enc_value(o[key], text, kept, wide, empty)
            before = ', "'
        return text + '}'
    if t is list:
        if not o:
            return text + '[]'
        text += '['
        first = True
        for value in o:
            if first:
                first = False
            else:
                text += ', '
            text = enc_value(value, text, kept, wide, empty)
        return text + ']'
    if o is None:
        return text + 'null'
    if o is True:
        return text + 'true'
    return text + 'false'


SIMPLE = {'key1': 0, 'key2': True, 'key3': 'value', 'key4': 'foo',
          'key5': 'string'}
NESTED = {'key1': 0, 'key2': SIMPLE, 'key3': 'value', 'key4': SIMPLE,
          'key5': SIMPLE, 'key': 'ąćż'}
DOCS = [{}, SIMPLE, NESTED, [NESTED] * 60, {'a': {'b': 'x'}, 'k': 'ą'},
        {'w%d' % i: w for i, w in enumerate(WORDS)}, [WORDS, None, [], 7],
        {'q"uote': 'tab\there', 'back\\slash': 'new\nline'}]


def encoder(wide, empty, keep):
    out = []
    for doc in DOCS:
        kept = [] if keep else None
        text = enc_value(doc, '', kept, wide, empty)
        out.append((text, kept))
    return out


CASES = [
    ('fstrings', [(WORDS,), ([],)], {}),
    ('passed', [(WORDS,), (ASCII,), ([],)], {}),
    ('passed_identity', [('ab',), ('',), ('\xe9',)], {}),
    ('returned', [(WORDS,), (ASCII,), ([],)], {}),
    ('recursion', [(4,), (0,)], {}),
    ('generators', [(WORDS,), (ASCII,)], {}),
    ('raised', [(WORDS,)], {}),
    ('kinds', [(3,), (0,)], {}),
    ('huge', [(20000,)], {}),
    ('frame_read', [(WORDS,)], {}),
    ('to_c', [(WORDS,)], {}),
    ('aliases', [(WORDS,)], {}),
    ('encoder', [(False, False, False), (False, False, True),
                 (False, True, False), (True, False, True),
                 (True, True, True)], {}),
]
