/***************************************************************/
/***            Psyco equivalent of longobject.h               ***/
/***************************************************************/

#ifndef _PSY_LONGOBJECT_H
#define _PSY_LONGOBJECT_H

#include "pabstract.h"
#include "pobject.h"

#define PsycoLong_Check(tp) PyType_TypeCheck(tp, &PyLong_Type)

/* An int's tag, which holds its sign and its number of digits, and its
   first digit, which is its value when it has only one digit (it is
   compact) */
#define LONG_lv_tag                                                           \
    UNSIGNED_FIELD(PyLongObject, uintptr_t, long_value.lv_tag, OB_type)
#define LONG_digit0                                                           \
    UNSIGNED_FIELD(PyLongObject, digit, long_value.ob_digit, LONG_lv_tag)
/* An int's value as a machine word. It isn't a C field, so it is never
   read from memory: it is a virtual int's value, or a run-time int's once
   read (PsycoLong_AsWord). */
#define iLONG_WORD FIELDS_TOTAL(LONG_digit0)
#define LONG_TOTAL (iLONG_WORD + 1)

/* Ints not made yet: a virtual int is only its value, a machine word,
   until something needs the object, which PyLong_FromLong makes */
extern VirtualSource psyco_computed_long;

/* A virtual int of the machine word 'word'. Consumes the reference to
   'word'. */
static inline Value *
PsycoLong_FROM_WORD(Value *word)
{
    Value *result = Value_New(VirtualTime_New(&psyco_computed_long));
    result->array = ValueArray_New(LONG_TOTAL);
    result->array->items[iOB_TYPE] =
        Value_New(CompileTime_New((long)&PyLong_Type));
    result->array->items[iLONG_WORD] = word;
    return result;
}

/* The value of the int 'v' as a machine word, borrowed. Gives NULL with no
   exception set where it isn't one: an int too big for a word, or, at run
   time, an int of more than one digit. Gives NULL with an exception set
   for an error. */
Value *PsycoLong_AsWord(CompilerState *state, Value *v);

Value *PsycoLong_AsLong(CompilerState *state, Value *v);
bool PsycoLong_AsDouble(CompilerState *state, Value *v, Value **vd);
Value *PsycoLong_FromUnsignedLong(CompilerState *state, Value *v);
Value *PsycoLong_FromLong(CompilerState *state, Value *v);
Value *PsycoLong_FROM_LONG(CompilerState *state, Value *v); /* consumes v */

#endif /* _PSY_LONGOBJECT_H */
