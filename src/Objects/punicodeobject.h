#ifndef _PSY_UNICODEOBJECT_H
#define _PSY_UNICODEOBJECT_H

#include "pabstract.h"
#include "pobject.h"

/* the fields of a str every kind shares (PyASCIIObject); 'state' is read
   as its low byte, as the rest of the word may be uninitialised */
#define UNICODE_length NONNEG_FIELD(PyASCIIObject, length, OB_type)
#define UNICODE_hash DEF_FIELD(PyASCIIObject, hash, UNICODE_length)
#define UNICODE_state \
    FREAD_AS(uint8_t, DEF_FIELD(PyASCIIObject, state, UNICODE_hash))
#define iUNICODE_LENGTH FIELD_INDEX(UNICODE_length)

/* stringlib/eq.h:unicode_eq */
static inline int
le_unicode_eq(PyObject *a, PyObject *b)
{
    if (PyUnicode_GET_LENGTH(a) != PyUnicode_GET_LENGTH(b))
        return 0;
    if (PyUnicode_GET_LENGTH(a) == 0)
        return 1;
    if (PyUnicode_KIND(a) != PyUnicode_KIND(b))
        return 0;
    return memcmp(PyUnicode_1BYTE_DATA(a), PyUnicode_1BYTE_DATA(b),
                  PyUnicode_GET_LENGTH(a) * PyUnicode_KIND(a)) == 0;
}

/* s.split() or s.split(sep), not yet built: a virtual list that
   PyUnicode_Split makes when anything else reads it. */
EXTERNFN bool
PsycoUnicode_IsSplitList(vinfo_t *v);

/* iter() of such a list that only the caller holds: a virtual sequence
   iterator over it that scans the string as FOR_ITER asks for items
   (PsycoUnicode_SplitNext), so the list is made only if the iterator is
   forced. */
EXTERNFN vinfo_t *
PsycoUnicode_SplitIter(PsycoObject *po, vinfo_t *list);

/* the next item of such an iterator 'it' over 'list', as piter_iternext
   gives (NULL with StopIteration set when it ends) */
EXTERNFN vinfo_t *
PsycoUnicode_SplitNext(PsycoObject *po, vinfo_t *it, vinfo_t *list);

/* a key for a dict probe: a pending lower() or upper() is built with its
   hash set in the same pass; anything else is left as it is. false on an
   error. */
EXTERNFN bool
PsycoUnicode_ForceKey(PsycoObject *po, vinfo_t *v);

/* A str key not built, as the copies of lookdict_unicode and
   lookdict_unicode_nodummy read it (the str_key representation): its
   characters, ASCII, and its length. */
typedef struct {
    const Py_UCS1 *data;
    Py_ssize_t length;
} le_strkey_t;

/* a view or a case map: true with (borrowed) its root, start and length,
   and 'map' -1 (a view), 0 (lower) or 1 (upper) */
EXTERNFN bool
PsycoUnicode_KeyParts(vinfo_t *v, vinfo_t **root, vinfo_t **start,
                      vinfo_t **len, long *map);

/* at run time, such a key of root[start:start + len] with its hash as
   unicode_hash would give it, the characters of a case map written into
   'buf' (LE_KEY_BUF bytes); 0 where it can't be read so (root not compact
   ASCII, a case map longer than the buffer) */
#define LE_KEY_BUF 128
EXTERNFN int
PsycoUnicode_KeyChars(le_strkey_t *k, Py_hash_t *hash, char *buf,
                      PyObject *root, Py_ssize_t start, Py_ssize_t len,
                      long map);

/* str.join(self, x) */
EXTERNFN vinfo_t *
PsycoUnicode_Join(PsycoObject *po, vinfo_t *self, vinfo_t *x);

#endif /* _PSY_UNICODEOBJECT_H */
