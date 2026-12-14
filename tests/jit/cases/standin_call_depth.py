# Standins compiled at the end of a long chain of compiled calls, where a
# call is made through CPython instead: a standin's own objects are passed
# to its other functions and returned from its class's call as they are,
# never as the builtin's object, at every depth. Each chain is a run of
# functions too big to inline, so each is a compiled call, ending in one
# that steps reversed() and enumerate() objects.

LINK = '''
def link_{chain}_{k}(seq, n):
    t = 0
    for x in range(n):
        t += x
    for x in range(n):
        t -= x
    for x in range(n):
        t += x
    return {call}
'''

END = '''
def end_{chain}(seq, n):
    it = reversed(seq)
    e = enumerate(it)
    lst = list(seq)
    out = [type(it) is reversed, type(e) is enumerate,
           type(reversed(lst)) is type(iter(reversed(lst)))]
    for i, j in enumerate(reversed(seq)):
        if not j:
            continue
        out.append((i, j))
    for x in reversed(list(seq)):
        out.append(x)
    return out
'''

CHAINS = 14


def _chain(chain):
    src = END.format(chain=chain)
    for k in range(chain):
        call = ('end_%d(seq, n)' % chain if k == chain - 1 else
                'link_%d_%d(seq, n)' % (chain, k + 1))
        src += LINK.format(chain=chain, k=k, call=call)
    exec(src, globals())
    return globals()['link_%d_0' % chain if chain else 'end_0']


TOPS = [_chain(chain) for chain in range(CHAINS)]


def chains(n):
    return [top((0, 0, n, 1), 2) for top in TOPS]


CASES = [
    ('chains', [(3,)] * 4, {}),
]
