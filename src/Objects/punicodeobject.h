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
   characters, of its canonical kind, their kind and its length. */
typedef struct {
    const Py_UCS1 *data;
    Py_ssize_t length;
    int kind;
} le_strkey_t;

/* whether v is a view that may be kept as a str block of its own
   (pstrbuild.h:PsycoStr_Keep): of no parent view, and no alias, which
   decide its identity */
EXTERNFN bool
PsycoUnicode_ViewKeepable(vinfo_t *v);

/* a view or a case map: true with (borrowed) its root, start and length,
   and 'map' -1 (a view), 0 (lower) or 1 (upper) */
EXTERNFN bool
PsycoUnicode_KeyParts(vinfo_t *v, vinfo_t **root, vinfo_t **start,
                      vinfo_t **len, long *map);

/* the same for a dict key: also a character whose code point may be from
   256 up, with 'root' its code point, 'start' and 'len' its length, and
   'map' LE_KEY_CHAR. A character known to be below 256 is not one: made
   real, it is CPython's cached string, whose hash is kept. */
#define LE_KEY_CHAR 2
EXTERNFN bool
PsycoUnicode_DictKeyParts(vinfo_t *v, vinfo_t **root, vinfo_t **start,
                          vinfo_t **len, long *map);

/* at run time, such a key of root[start:start + len] with its hash as
   unicode_hash would give it, the characters of a case map or a
   character written into 'buf' (LE_KEY_BUF bytes); 0 where it can't be
   read so (root not compact ASCII, a case map longer than the buffer) */
#define LE_KEY_BUF 128
EXTERNFN int
PsycoUnicode_KeyChars(le_strkey_t *k, Py_hash_t *hash, char *buf,
                      PyObject *root, Py_ssize_t start, Py_ssize_t len,
                      long map);

/* str.join(self, x) */
EXTERNFN vinfo_t *
PsycoUnicode_Join(PsycoObject *po, vinfo_t *self, vinfo_t *x);

/* a one-character str not made yet, its code point a word
   (punicodeobject.c "characters") */
EXTERNFN bool
PsycoUnicode_IsChar(vinfo_t *v);
/* such a character of code point 'code', a word known to be in
   range(0x110000) */
EXTERNFN vinfo_t *
PsycoUnicode_Char(PsycoObject *po, vinfo_t *code);
/* the code point of a character (borrowed), or NULL */
EXTERNFN vinfo_t *
PsycoUnicode_CharCode(vinfo_t *v);
/* str_form's answer for v: 1 with the kind of its characters and their
   offset in it, read once and kept (an exact compact str, constant or
   run time); 0 where compiled code doesn't read them; -1 on an error or
   a promotion */
EXTERNFN int
PsycoUnicode_Form(PsycoObject *po, vinfo_t *v, int *kind, long *data);
/* the code point of a character known to be below 256 (borrowed), or
   NULL */
EXTERNFN vinfo_t *
PsycoUnicode_SmallCharCode(vinfo_t *v);
/* the state byte's bits that say where a compact str's characters are
   (under 'mask': an ASCII str's, a 1-byte str's) and the offsets of
   those characters, as found at start-up */
EXTERNFN void
PsycoUnicode_Forms(unsigned char *mask, unsigned char *ascii,
                   unsigned char *kind1, long *data_ascii, long *data_compact);
/* ord() of a character or a one-character exact str: a new reference to
   the code point; (vinfo_t *)1 where it isn't read here */
EXTERNFN vinfo_t *
PsycoUnicode_Ord(PsycoObject *po, vinfo_t *v);
/* 'ch in k', ch a character and k a constant str or frozenset: a known
   int; (vinfo_t *)1 where it isn't answered here */
EXTERNFN vinfo_t *
PsycoUnicode_CharIn(PsycoObject *po, vinfo_t *ch, PyObject *k);
/* the next character of a str iterator over 'seq' at 'index': 1 with *r
   the character, 0 at the end, 2 where it isn't read here, -1 */
EXTERNFN int
PsycoUnicode_IterChar(PsycoObject *po, vinfo_t *seq, vinfo_t *index,
                      vinfo_t **r);

/* the longest constant compared word by word, in bytes */
#define EQ_WORDS_MAX 16
/* 'v holds n units equal to k's, of 'bytes' bytes' (at most EQ_WORDS_MAX),
   for v whose units start at offset 'data', 8-aligned, and are followed by
   at least one more byte, and 'len' its length in units: the length and one
   or two words compared at once. An aligned word holding a byte of v never
   crosses into another page, so the first word can be read whatever v's
   length, and the bytes past v's end are masked or make the lengths differ
   anyway; the second is read only where the lengths are equal (else the
   first again). A condition code. */
EXTERNFN condition_code_t
PsycoWords_Eq(PsycoObject *po, vinfo_t *v, vinfo_t *len, long data,
              const void *k, Py_ssize_t n, long bytes);
/* 'code in cps', the n sorted distinct code points cps: a known int, 1 if
   in. In each window of CHAR_TABLE_MAX code points, one is an int compare,
   a run of them a range test, others a table of bytes kept with the code;
   (vinfo_t *)1 where they need more than a few windows. */
#define CHAR_TABLE_MAX 1024
EXTERNFN vinfo_t *
PsycoCode_In(PsycoObject *po, vinfo_t *code, const Py_UCS4 *cps, Py_ssize_t n);

#endif /* _PSY_UNICODEOBJECT_H */
