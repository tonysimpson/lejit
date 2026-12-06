/* What generators.h declares and no area has built yet: each aborts.
   An area deletes the ones it builds; this file goes with the last. */
#include "generators.h"

#define UNBUILT(name) \
    Py_FatalError("LeJIT: generators-rebuild: " name " not built yet")

/* compact form, stubs, the switch, the stack pool */
DEFINEVAR code_t *le_gen_start_stub;
DEFINEVAR code_t *le_gen_running_stubs;
DEFINEVAR code_t *le_gen_finished_stubs;
DEFINEVAR code_t *le_gen_handoff_stub;
DEFINEVAR char *le_gen_no_stack;

DEFINEFN le_gen_kind_t
le_gen_kind_of(PyCodeObject *co)
{
    UNBUILT("le_gen_kind_of");
}
DEFINEFN int
le_gen_state(code_t *call)
{
    UNBUILT("le_gen_state");
}
DEFINEFN le_gen_words_t *
le_gen_words_of(PyObject *g)
{
    UNBUILT("le_gen_words_of");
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
DEFINEFN char *
le_gen_stack_new(size_t size)
{
    UNBUILT("le_gen_stack_new");
}
DEFINEFN void
le_gen_stack_free(char *stack)
{
    UNBUILT("le_gen_stack_free");
}
DEFINEFN void
le_gen_stacks_each(void (*fn)(char *stack, void *arg), void *arg)
{
    UNBUILT("le_gen_stacks_each");
}
DEFINEFN vinfo_t *
psyco_gen_resume(PsycoObject *po, vinfo_t *vgen, vinfo_t *vsent, int how,
                 int *context)
{
    UNBUILT("psyco_gen_resume");
}

/* real form */
DEFINEFN PyObject *
le_gen_make_real(le_compact_t *c)
{
    UNBUILT("le_gen_make_real");
}
DEFINEFN bool
le_gen_is_ours(PyObject *g)
{
    UNBUILT("le_gen_is_ours");
}
DEFINEFN le_gen_words_t *
le_gen_real_words(PyObject *g)
{
    UNBUILT("le_gen_real_words");
}
DEFINEFN void
le_gen_publish(PyObject *g)
{
    UNBUILT("le_gen_publish");
}
DEFINEFN void
le_gen_publish_running(PyObject *g)
{
    UNBUILT("le_gen_publish_running");
}
DEFINEFN PyObject *
le_gen_hook(PyThreadState *ts, le_frame_t *f, int throwflag)
{
    UNBUILT("le_gen_hook");
}
DEFINEFN PyObject *
le_gen_frame_object(PyObject *g)
{
    UNBUILT("le_gen_frame_object");
}
DEFINEFN int
le_gen_types_init(void)
{
    UNBUILT("le_gen_types_init");
}
DEFINEFN void
psyco_gen_publish(PsycoObject *po, vinfo_t *vreal, int at_await)
{
    UNBUILT("psyco_gen_publish");
}

/* walks, records, frames */
DEFINEFN le_call_record_t *
le_gen_record(le_gen_words_t *w)
{
    UNBUILT("le_gen_record");
}
DEFINEFN void
le_gen_refs(le_gen_words_t *w, void (*give)(PyObject *))
{
    UNBUILT("le_gen_refs");
}
DEFINEFN PyObject *
le_gen_awaited(le_gen_words_t *w)
{
    UNBUILT("le_gen_awaited");
}
DEFINEFN int
le_gen_locals_write(PyObject *g, int i, PyObject *v)
{
    UNBUILT("le_gen_locals_write");
}
DEFINEFN void
le_gen_paused_each(void (*mark)(code_t *at, void *arg), void *arg)
{
    UNBUILT("le_gen_paused_each");
}

/* close, throw, drop, async */
DEFINEFN int
le_gen_close(PyObject *g, le_gen_words_t *w)
{
    UNBUILT("le_gen_close");
}
DEFINEFN le_send_t
le_gen_throw(PyObject *g, le_gen_words_t *w, PyObject *typ, PyObject *val,
             PyObject *tb, PyObject **out)
{
    UNBUILT("le_gen_throw");
}
DEFINEFN void
le_gen_drop(le_compact_t *c)
{
    UNBUILT("le_gen_drop");
}
DEFINEFN bool
le_agen_running(le_gen_words_t *w)
{
    UNBUILT("le_agen_running");
}
DEFINEFN int
le_agen_first_step(PyObject *agen)
{
    UNBUILT("le_agen_first_step");
}
DEFINEVAR PyTypeObject le_asend_type, le_athrow_type;
