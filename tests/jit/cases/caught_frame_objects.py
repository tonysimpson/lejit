# A caught exception makes no more frame objects than CPython makes for its
# traceback (counted in lejit._core._stats()['frame_objects']).
import sys

CHECKED = {'checked': 'reads lejit._core._stats'}


def _made():
    lejit = sys.modules.get('lejit')
    if lejit is None or not lejit._started:
        return 0
    return lejit._core._stats()['frame_objects']


def none_made(work, *args):
    before = _made()
    result = work(*args)
    return result, _made() - before


def _fails(i):
    if i % 3 == 0:
        raise ValueError(i)
    return i


def _catches(n):
    out = []
    for i in range(n):
        try:
            out.append(_fails(i))
        except ValueError:
            out.append(-1)
    return out


def exceptions(n):
    # CPython makes a frame object for each raising call and one for the
    # catching frame, which it keeps
    out, made = none_made(_catches, n)
    return out, made <= out.count(-1) + 1


def _missing(d, k):
    try:
        return d[k]
    except KeyError:
        raise AttributeError(k)


def _raises_in_handler(n):
    out = []
    for i in range(n):
        try:
            _missing({}, i)
        except AttributeError as e:
            # the KeyError's entry and the AttributeError's are one frame's
            out.append(e.__traceback__.tb_next.tb_frame is
                       e.__context__.__traceback__.tb_frame)
    return out


def raise_in_handler(n):
    # one frame object for each call of _missing, and one for the catching
    # frame at each catch (CPython keeps one for the whole call: IDENTITY)
    out, made = none_made(_raises_in_handler, n)
    return out, made <= 2 * n


def _raises_caught(i):
    try:
        raise ValueError(i)
    except ValueError as e:
        saved = e
    try:
        raise saved
    except ValueError as e:
        return e.__traceback__.tb_frame is sys._getframe()


def _raises_saved(n):
    return [_raises_caught(i) for i in range(n)]


def raise_saved(n):
    out, made = none_made(_raises_saved, n)
    return out, made <= n + 1


CASES = [
    ('exceptions', [(20,)], CHECKED),
    ('raise_in_handler', [(20,)], CHECKED),
    ('raise_saved', [(20,)], CHECKED),
]

# accepted differences of snapshot frames (snapshot_frames.py)
from snapshot_frames import marked, IDENTITY, MADE_THEN, DEAD, ENDED, FUNCTION
CASES = marked(CASES, {
    'exceptions': IDENTITY,
})
