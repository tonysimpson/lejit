/* Replacing a C function in another library, for every caller.

   The function's first bytes become a jump to the replacement. The
   instructions they held are moved elsewhere, in front of a jump back past
   them, so the original can still be called. */
#ifndef _IPATCH_H
#define _IPATCH_H

/* From now on every call of 'fn' runs 'by' instead.

   Returns what to call to run the original. Returns NULL, with nothing
   changed, when it can't be done: 'fn' is too short for the jump, it
   starts with an instruction this file can't move, no page can be mapped
   near it, or its page can't be made writable.

   Call it with the GIL held, before another thread could be running the
   first bytes of 'fn'. */
void *patch_entry(void *fn, void *by);

#endif /* _IPATCH_H */
