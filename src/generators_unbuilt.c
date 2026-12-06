/* What generators.h declares and no area has built yet: each aborts.
   An area deletes the ones it builds; this file goes with the last. */
#include "generators.h"

#define UNBUILT(name) \
    Py_FatalError("LeJIT: generators-rebuild: " name " not built yet")

/* compact form, stubs, the switch, the stack pool */
DEFINEFN code_t *
le_gen_start_enter(le_gen_words_t *w, PyObject *sent, long k)
{
    UNBUILT("le_gen_start_enter");
}

DEFINEFN le_layout_t *
le_gen_layout(PyCodeObject *co)
{
    UNBUILT("le_gen_layout");
}
DEFINEFN le_compact_t *
le_gen_create(PyFunctionObject *func, PyObject *const *args, Py_ssize_t nargs)
{
    UNBUILT("le_gen_create");
}
DEFINEFN le_send_t
le_gen_send_c(le_gen_words_t *w, PyObject *sent, PyObject **out)
{
    UNBUILT("le_gen_send_c");
}
DEFINEFN le_send_t
le_gen_throw_c(le_gen_words_t *w, PyObject **out)
{
    UNBUILT("le_gen_throw_c");
}
DEFINEFN le_send_t
le_gen_throw_in_c(le_gen_words_t *w, PyObject **out)
{
    UNBUILT("le_gen_throw_in_c");
}
DEFINEFN vinfo_t *
psyco_gen_resume(PsycoObject *po, vinfo_t *vgen, vinfo_t *vsent, int how,
                 int *context)
{
    UNBUILT("psyco_gen_resume");
}
