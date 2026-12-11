# Why a case's frames differ from CPython's: the frame object of a compiled
# frame is a snapshot, made anew for each request (accepted, Tony 9-11 Dec
# 2026). Not a case file: it has no CASES.

IDENTITY = ('A compiled frame gives a new frame object for each request '
            '(accepted, Tony 9-11 Dec 2026)')
MADE_THEN = ("A compiled frame's frame object shows its locals and line as "
             'they were when it was made (accepted, Tony 9-11 Dec 2026)')
HELD = ("A traceback's frame holds the locals as they were when the "
        'exception passed, as long as the traceback lives (accepted, Tony '
        '9-11 Dec 2026)')
FUNCTION = ("A compiled frame's frame object holds its function (accepted, "
            'Tony 11 Dec 2026)')


def marked(cases, why):
    """the cases, each one named in 'why' expected to fail for its reason"""
    return [(name, calls, dict(opts, xfail=why[name]) if name in why else opts)
            for name, calls, opts in cases]
