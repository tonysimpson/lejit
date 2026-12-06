/* Generators' compact form, their states and their tiny stacks
   (generators.h). */
#include "generators.h"
#include <pthread.h>

DEFINEFN le_gen_kind_t
le_gen_kind_of(PyCodeObject *co)
{
    if (co->co_flags & CO_COROUTINE)
        return LE_GEN_COROUTINE;
    if (co->co_flags & CO_ASYNC_GENERATOR)
        return LE_GEN_ASYNC;
    return LE_GEN_GENERATOR;
}

DEFINEFN int
le_gen_state(code_t *call)
{
    if (call == le_gen_start_stub)
        return LE_GEN_CREATED;
    if (LE_GEN_IS_RUNNING(call))
        return LE_GEN_RUNNING;
    if (LE_GEN_IS_FINISHED(call))
        return LE_GEN_FINISHED;
    if (call == le_gen_handoff_stub)
        return LE_GEN_HANDED_OFF;
    return LE_GEN_SUSPENDED;
}

DEFINEFN le_gen_words_t *
le_gen_words_of(PyObject *g)
{
    le_compact_t *c;
    if ((uintptr_t)g & LE_COMPACT_TAG) {
        c = (le_compact_t *)((uintptr_t)g - LE_COMPACT_TAG);
        if (!(c->head & LE_COMPACT_TAG))
            return LE_GEN_BLOCK_WORDS(c);
        g = (PyObject *)LE_COMPACT_POINTER(c->head);
    }
    return le_gen_is_ours(g) ? le_gen_real_words(g) : NULL;
}

/*** The pool of tiny stacks ***/

/* A stack's memory: this header, the stack, then its top's words
   (le_gen_top_t), whose end is the stack's address. Stacks handed out are
   on one list, which the code manager's mark walks (le_gen_stacks_each);
   stacks given back go on their thread's free list of their class. */
typedef struct pool_head_s {
    struct pool_head_s *next, *prev;
    int cls;
} pool_head_t;
#define POOL_HEAD ((sizeof(pool_head_t) + 15) & ~(size_t)15)
/* class k holds stacks of LE_GEN_POOL_MIN << k bytes, header included */
#define LE_GEN_POOL_MIN 512
#define LE_GEN_POOL_CLASSES 12

/* the stacks handed out, a ring, held by the GIL */
static pool_head_t handed_out = {&handed_out, &handed_out, -1};
static __thread pool_head_t *free_lists[LE_GEN_POOL_CLASSES];
static pthread_key_t free_key;
static pthread_once_t free_key_once = PTHREAD_ONCE_INIT;

static void
free_lists_drop(void *unused)
{
    int k;
    pool_head_t *h, *next;
    (void)unused;
    for (k = 0; k < LE_GEN_POOL_CLASSES; k++) {
        for (h = free_lists[k]; h != NULL; h = next) {
            next = h->next;
            PyMem_RawFree(h);
        }
        free_lists[k] = NULL;
    }
}

static void
free_key_make(void)
{
    if (pthread_key_create(&free_key, free_lists_drop) != 0)
        psyco_fatal_msg("LeJIT: no thread key for generator stacks");
}

static char *
stack_of(pool_head_t *h)
{
    return (char *)h + ((size_t)LE_GEN_POOL_MIN << h->cls);
}

static pool_head_t *
head_of(char *stack)
{
    size_t size = LE_GEN_TOP(stack)->size;
    return (pool_head_t *)(stack - size);
}

DEFINEFN char *
le_gen_stack_new(size_t size)
{
    size_t need = POOL_HEAD + size + sizeof(le_gen_top_t);
    int cls = 0;
    pool_head_t *h;
    char *stack;
    while (((size_t)LE_GEN_POOL_MIN << cls) < need)
        if (++cls == LE_GEN_POOL_CLASSES) {
            PyErr_NoMemory();
            return NULL;
        }
    h = free_lists[cls];
    if (h != NULL)
        free_lists[cls] = h->next;
    else {
        pthread_once(&free_key_once, free_key_make);
        /* a thread that gives stacks back has them dropped as it ends */
        if (pthread_getspecific(free_key) == NULL)
            pthread_setspecific(free_key, (void *)1);
        h = PyMem_RawMalloc((size_t)LE_GEN_POOL_MIN << cls);
        if (h == NULL) {
            PyErr_NoMemory();
            return NULL;
        }
        h->cls = cls;
    }
    h->next = handed_out.next;
    h->prev = &handed_out;
    handed_out.next->prev = h;
    handed_out.next = h;
    stack = stack_of(h);
    memset(LE_GEN_TOP(stack), 0, sizeof(le_gen_top_t));
    LE_GEN_TOP(stack)->size = stack - (char *)h;
    return stack;
}

DEFINEFN void
le_gen_stack_free(char *stack)
{
    pool_head_t *h = head_of(stack);
    h->prev->next = h->next;
    h->next->prev = h->prev;
    h->next = free_lists[h->cls];
    h->prev = NULL;
    free_lists[h->cls] = h;
}

DEFINEFN void
le_gen_stacks_each(void (*fn)(char *stack, void *arg), void *arg)
{
    pool_head_t *h, *next;
    for (h = handed_out.next; h != &handed_out; h = next) {
        next = h->next;
        fn(stack_of(h), arg);
    }
}

/* the top an unstarted generator's resume writes its two words in */
static le_gen_top_t no_stack_top;
DEFINEVAR char *le_gen_no_stack = (char *)(&no_stack_top + 1);
