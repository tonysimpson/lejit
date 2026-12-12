/***************************************************************/
/***     Values of compiled frames shown through proxies      ***/
/***************************************************************/

#ifndef _FRAMEPROXY_H
#define _FRAMEPROXY_H

#include "../psyco.h"
#include "../compact.h"

/* A frame read (f_locals, locals() of another frame, a traceback's or a
   generator's frame) shows a compiled frame's compact and virtual values
   through ProxyLocal objects (frameproxy.c), so that reading makes nothing
   real and the frame keeps its blocks. A proxy reads through to the value
   when asked: str, repr, format, len, bool, dir, and attribute and item
   reads, a compact part read giving a proxy again. Anything else (a write,
   a comparison, hash, iteration, a method call, passing it to C) makes the
   value real and hands its frame to ceval, then goes to the real object,
   which the proxy forwards to from then on. Once its frame has gone, a
   proxy whose value isn't real raises ReferenceError.

   A proxy of a block names the block, which it counts. A proxy of a
   virtual value names where the frame holds it: local 'local' of its
   frame's level, then each part's index in its vinfo_t's array along
   'path' ('depth' of them), read again from the record of the call the
   frame is in now. */
#define LE_PROXY_PATH 4

/* le_proxy_block: block c of the frame object 'frame' read (borrowed;
   'ret' and 'base' where its machine frame is, for the message), as a
   reader is given it: a new proxy, or its real object where C code made
   it real; a new reference, NULL with an exception. le_proxy_local: the
   same for a virtual value, as above, of type tp (NULL: unknown). */
EXTERNFN PyObject *
le_proxy_block(PyObject *frame, le_compact_t *c, void *ret, void *base);
EXTERNFN PyObject *
le_proxy_local(PyObject *frame, int local, const signed char *path, int depth,
               void *ret, void *base, PyTypeObject *tp);
/* whether o is a proxy; le_proxy_real: the real object it stands for,
   made real and its frame handed off as any use that hands off makes it,
   a new reference; NULL with an exception */
EXTERNFN bool
le_proxy_check(PyObject *o);
EXTERNFN PyObject *
le_proxy_real(PyObject *o);
EXTERNFN void
le_proxy_init(void);
/* the frame of the frame object 'frame' has ended, or the object is no
   longer its running frame's: its proxies let it go, each holding the
   real object where its value was made real, else dead. The caller holds
   a reference to 'frame'. */
EXTERNFN void
le_proxy_frame_gone(PyObject *frame);
/* le_proxy_sweep: each proxy lets go of its block where the block is
   real (holding the real object from then on), and of its block and frame
   object where its frame has gone: before gc.collect() and the
   collections that look for cycles of blocks, so neither a frame object
   whose f_locals holds its proxies nor a block holding a real object that
   holds its proxy waits for the collector */
EXTERNFN void
le_proxy_sweep(void);

/* What frames.c gives the proxies of the frame object 'frame' read.
   le_proxy_frame_running: whether its compiled frame still runs (or waits
   to go on in ceval). le_proxy_frame_hand_off: that frame goes on in ceval
   after the call it waits in, or as its paused body is next resumed,
   where it can. le_proxy_frame_value: the virtual value a proxy names, a
   new reference: with 'real', made real, written to its local and the
   frame handed off; else a view of it built for the reader, its
   compact and changing parts given as proxies. NULL with no exception
   where the frame has gone, or the value with it. */
EXTERNFN bool
le_proxy_frame_running(PyObject *frame);
EXTERNFN void
le_proxy_frame_hand_off(PyObject *frame);
EXTERNFN PyObject *
le_proxy_frame_value(PyObject *frame, int local, const signed char *path,
                     int depth, bool real);

#endif /* _FRAMEPROXY_H */
