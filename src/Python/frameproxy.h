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

/* Where a proxy's frame is: a compiled frame named by its machine
   frame's frame base and return address (as the frame base word gives it,
   before any hand-off), its level among the machine frame's (0 the
   machine frame, then each frame inlined in it) and its code; for a
   generator's body, by its generator's words in place of the two
   addresses. A proxy holds no frame object, so a frame read makes no
   cycle through the f_locals dict holding its proxies: whether the frame
   still runs is found when the proxy is used. A later frame at exactly
   the same place passes for it. A body's proxy holds nothing of its
   generator either: it names the body's frame record, which moves with
   the body's tiny stack, and the body's end marks it dead
   (le_proxy_body_ended). */
typedef struct {
    char *base;
    void *ret;
    int kept;
    PyCodeObject *co;             /* borrowed */
    struct le_gen_words_s *words; /* a body's generator's words, or NULL */
} le_proxy_place_t;

/* le_proxy_block: block c of the frame at 'place', as a reader is given
   it: a new proxy, or its real object where C code made it real; a new
   reference, NULL with an exception. le_proxy_local: the same for a
   virtual value, as above, of type tp (NULL: unknown). */
EXTERNFN PyObject *
le_proxy_block(const le_proxy_place_t *place, le_compact_t *c);
EXTERNFN PyObject *
le_proxy_local(const le_proxy_place_t *place, int local,
               const signed char *path, int depth, PyTypeObject *tp);
/* whether o is a proxy; le_proxy_real: the real object it stands for,
   made real and its frame handed off as any use that hands off makes it,
   a new reference; NULL with an exception */
EXTERNFN bool
le_proxy_check(PyObject *o);
EXTERNFN PyObject *
le_proxy_real(PyObject *o);
EXTERNFN void
le_proxy_init(void);
/* le_proxy_sweep: each proxy lets go of its block where the block is
   real (holding the real object from then on), or where its frame has
   gone: before gc.collect() and the collections that look for cycles of
   blocks, so a block holding a real object that holds its proxy doesn't
   wait for its frame's next use */
EXTERNFN void
le_proxy_sweep(void);

/* What frames.c gives proxies of the frame at 'place'.
   le_proxy_place_running: whether that compiled frame still runs (or
   waits to go on in ceval). le_proxy_place_hand_off: it goes on in ceval
   after the call it waits in, or as its paused body is next resumed,
   where it can, -1 with MemoryError if there's no memory for it.
   le_proxy_place_value: the virtual value a proxy names, a
   new reference: with 'real', made real, written to its local and the
   frame handed off; else a view of it built for the reader, its compact
   and changing parts given as proxies. NULL with no exception where the
   frame has gone, or the value with it. */
EXTERNFN bool
le_proxy_place_running(const le_proxy_place_t *place);
EXTERNFN int
le_proxy_place_hand_off(const le_proxy_place_t *place);
EXTERNFN PyObject *
le_proxy_place_value(const le_proxy_place_t *place, int local,
                     const signed char *path, int depth, bool real);
/* le_proxy_place_body: the frame record of the body at 'place', made if
   need be, counting one more proxy of it; NULL if there is no memory.
   le_proxy_body_words: the words of that body's generator now, and in
   *base its frame base now.
   le_proxy_body_let_go: one proxy fewer of it. */
struct le_frame_rec_s;
EXTERNFN struct le_frame_rec_s *
le_proxy_place_body(const le_proxy_place_t *place);
EXTERNFN struct le_gen_words_s *
le_proxy_body_words(struct le_frame_rec_s *r, char **base);
EXTERNFN void
le_proxy_body_let_go(struct le_frame_rec_s *r);
/* the body of record 'r' has ended: its proxies whose values aren't real
   are dead, and none names 'r' from now on (frameproxy.c) */
EXTERNFN void
le_proxy_body_ended(struct le_frame_rec_s *r);

#endif /* _FRAMEPROXY_H */
