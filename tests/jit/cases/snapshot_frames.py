# Why a case's frames differ from CPython's: the frame object of a compiled
# frame is a snapshot, made anew for each request (accepted, Tony 9-11 Dec
# 2026). Not a case file: it has no CASES.

IDENTITY = ('A compiled frame gives a new frame object for each request, '
            'even while its call runs (accepted, Tony 9-11 Dec 2026)')
MADE_THEN = ("A compiled frame's frame object shows its locals and line as "
             'they were when it was made (accepted, Tony 9-11 Dec 2026)')
DEAD = ('A frame an exception has left, between the raise and the catcher, '
        'gives its code, line and f_back but no locals (accepted, Tony 11 '
        'Dec 2026)')
ENDED = ("A compiled frame's frame object held after its call has ended "
         'gives no f_back and no locals, unless an exception left the frame '
         '(accepted, Tony 11 Dec 2026)')
LEFT_LINE = ('A frame an exception has left gives the line of the raise, '
             'not the line it left from through a finally block or an '
             "except that didn't match (waiting on Tony, 11 Dec 2026)")
GONE = ("A compiled frame's virtual value read through f_locals and used "
        'after the frame has returned raises ReferenceError (accepted, Tony '
        '12 Dec 2026)')
FUNCTION = ("A compiled frame's frame object holds its function (accepted, "
            'Tony 11 Dec 2026)')


def marked(cases, why):
    """the cases, each one named in 'why' expected to fail for its reason"""
    return [(name, calls, dict(opts, xfail=why[name]) if name in why else opts)
            for name, calls, opts in cases]
