/***************************************************************/
/*** Generic support code for Python-specific code generation  ***/
/***************************************************************/

#ifndef _PYCODEGEN_H
#define _PYCODEGEN_H

#include "vcompiler.h"
#include <ipyencoding.h>

/* Psyco's reference calls, on all three forms of a value, none changing
   it. A compact value's reference is its block word's (Objects/pobject.h:
   le_block_type), so each call counts the block and leaves it compact. Any
   other virtual has no reference of its own: its parts have theirs, and the
   calls work on its run-time object parts (source_virtual_t's
   pyobject_mask), as it moves with them.
   psyco_compact_block: compact v's block word, or a link or None's, which
   may be NULL at run time (RunTime_MaybeNull), or NULL where v is
   neither. psyco_compact_own: borrowed compact v owned, its block counted
   up and its lender let go. psyco_virtual_own: virtual v's parts owned, at
   any depth: need_reference on each, or psyco_compact_own where v is
   compact. */
EXTERNFN vinfo_t *
psyco_compact_block(vinfo_t *v);
EXTERNFN void
psyco_compact_own(PsycoObject *po, vinfo_t *v);
EXTERNFN void
psyco_virtual_own(PsycoObject *po, vinfo_t *v);

/* emit Py_INCREF(v): a compact value's block counted up. A word in memory
   holds a compact or a real value: the caller makes any other virtual one
   of them first. */
PSY_INLINE bool
psyco_incref_v(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *block;
    if (is_virtualtime(v->source)) {
        block = psyco_compact_block(v);
        extra_assert(block != NULL);
        if (block == NULL && !compute_vinfo(v, po))
            return false;
        if (block != NULL) {
            psyco_incref_rt(po, block);
            return true;
        }
    }
    psyco_incref_nv(po, v);
    return true;
}

/* emit Py_DECREF(v): a compact value's block counted down, and freed at
   zero; nothing for any other virtual */
PSY_INLINE void
psyco_decref_v(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *block;
    switch (gettime(v->source)) {
        case RunTime:
            psyco_decref_rt(po, v);
            break;

        case CompileTime:
            psyco_decref_c(po, (PyObject *)CompileTime_Get(v->source)->value);
            break;

        case VirtualTime:
            if ((block = psyco_compact_block(v)) == NULL)
                break;
            if (is_maybe_null(block->source))
                psyco_xdecref_rt(po, block);
            else
                psyco_decref_rt(po, block);
            break;
    }
}

/* emit Py_XDECREF(v): as psyco_decref_v, for a value that may be NULL */
PSY_INLINE void
psyco_xdecref_v(PsycoObject *po, vinfo_t *v)
{
    switch (gettime(v->source)) {
        case RunTime:
            psyco_xdecref_rt(po, v);
            break;

        case CompileTime:
            if (CompileTime_Get(v->source)->value != 0)
                psyco_decref_c(po,
                               (PyObject *)CompileTime_Get(v->source)->value);
            break;

        case VirtualTime:
            psyco_decref_v(po, v);
            break;
    }
}

/* can eat a reference if we had one in the first place, and
   if no one else will require it (i.e. there is only one reference
   left to 'vi'): a compact value's, its block word's where the frame owns
   it and nothing else holds the word; never a virtual's, which has none */
PSY_INLINE bool
eat_reference(vinfo_t *vi)
{
    vinfo_t *block;
    if (has_rtref(vi->source) && vi->refcount == 1) {
        vi->source = remove_rtref(vi->source);
        return true;
    }
    if (is_virtualtime(vi->source) && vi->refcount == 1 &&
        (block = psyco_compact_block(vi)) != NULL && block->refcount == 1 &&
        has_rtref(block->source)) {
        block->source = remove_rtref(block->source);
        return true;
    }
    return false;
}

/* force a reference to be consumed: a virtual's, other than a compact
   one's, moves with its parts, each owned */
PSY_INLINE void
consume_reference(PsycoObject *po, vinfo_t *vi)
{
    if (eat_reference(vi))
        return;
    if (is_virtualtime(vi->source) && psyco_compact_block(vi) == NULL)
        psyco_virtual_own(po, vi);
    else
        psyco_incref_v(po, vi);
}

/* make sure we have a reference on 'vi': a compact value's block owned,
   any other virtual's run-time parts */
PSY_INLINE void
need_reference(PsycoObject *po, vinfo_t *vi)
{
    if ((vi->source & (TimeMask | RunTime_NoRef)) ==
        (RunTime | RunTime_NoRef)) {
        vi->source = add_rtref(vi->source);
        psyco_incref_rt(po, vi);
    }
    else if (is_virtualtime(vi->source))
        psyco_virtual_own(po, vi);
}

#endif /* _PYCODEGEN_H */
