/***************************************************************/
/***               Where to enter compiled code              ***/
/***************************************************************/

#ifndef _ENTRYPOINT_H
#define _ENTRYPOINT_H

#include "psyco.h"

struct CodeRecord;

/* The code compiled for one code object with one set of globals and
   builtins. It stays while the code object and both dicts do, so call
   sites can keep a pointer to it: their function holds its code and its
   globals and builtins. */
typedef struct EntryPoint {
    struct CodeRecord *code_record; /* the one it is in */
    PyObject *globals;              /* borrowed */
    PyObject *builtins;             /* borrowed */
    /* the compiled code, NULL if not compiled yet */
    CodeBufferObject *codebuf;
    /* set while the code is compiled: compiling can run Python code, which
       can call the function again, in this thread or another */
    bool compiling;
    struct EntryPoint *next;
} EntryPoint;

/* LeJIT's record of a code object: its merge points and entry points.
   This is a weak reference to the code object. Python keeps it in the code
   object's own list, so we can find it quickly, and tells us when the code
   object is freed. co_extra can't do that reliably: if another interpreter
   frees the code object, that interpreter's cleanup functions are called
   instead of ours. */
typedef struct CodeRecord {
    PyWeakReference weakref;
    PyObject *merge_points; /* see mergepoints.h, NULL if not looked for yet */
    /* one for each globals and builtins it ran with */
    EntryPoint *entry_points;
} CodeRecord;

/* Returns NULL if there isn't one */
CodeRecord *find_code_record(PyCodeObject *co);

/* Makes one if there isn't one */
CodeRecord *get_code_record(PyCodeObject *co);

/* The entry point of 'co' for these globals and builtins, NULL if there
   isn't one */
EntryPoint *find_entry_point(PyCodeObject *co, PyObject *globals,
                             PyObject *builtins);

/* The entry point of 'co', a function's code, for these globals and builtins,
   both exact dicts, made if there isn't one. NULL if LeJIT can't compile
   'co', or can't watch the dicts to know when they are freed. */
EntryPoint *get_entry_point(PyCodeObject *co, PyObject *globals,
                            PyObject *builtins);

/* The compiled code of 'entry_point', an entry point of 'co', compiled now
   if it isn't yet. NULL while it is being compiled. */
CodeBufferObject *compile_entry_point(PyCodeObject *co,
                                      EntryPoint *entry_point);

#endif /* _ENTRYPOINT_H */
