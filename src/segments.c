/*
 * Stack segments. Where CPython makes a Python-to-Python call with no C
 * stack, a compiled call still takes a little, so deep recursion that
 * returns in CPython would overflow the thread's stack. Before such a call
 * compiled code compares the stack pointer with this thread's low mark
 * (x64/iencoding.c:psyco_stack_low); below it, it makes the call through
 * CPython instead, with le_call_as_direct, which runs it on a segment: a
 * stack of its own, with a guard page below. The callee is then a real
 * frame entered through the eval hook, as for any call made through C, so
 * nothing that walks frames needs to know about segments.
 *
 * The mark is half way down the thread's stack and each segment, leaving
 * room for the C code that compiled code calls; where CPython checks C
 * calls by the stack pointer, half way down the room a segment's limits
 * give (below), as compiled calls on it take from that room too. A thread
 * keeps one free segment for the next call; others are unmapped when their
 * call returns, and the kept one when the thread ends.
 *
 * A call compiled code makes through CPython where CPython would make it
 * with no C stack (a callee taking **kwargs, f(*args), a property's
 * getter) goes through le_call_as_direct too, which makes the same test,
 * so deep recursion through it moves to segments as well.
 *
 * Where CPython checks C calls by the stack pointer, the limits are the
 * segment's while on it. The room above its soft limit is what was left on
 * the stack it came from, plus what the calls there that CPython makes with
 * no C stack took (compiled direct calls, and le_call_as_direct's calls
 * down to the callee's run): only C, and calls CPython makes through C,
 * use it up, so C recursion between compiled calls (sum() of a generator
 * whose body calls on) still raises RecursionError.
 */
#include "segments.h"
#include "compact.h"
#include "initialize.h"
#include "x64/ipatch.h"
#include <pthread.h>
#include <signal.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <unistd.h>

/* the kernel's number for it, where the headers are older (manylinux) */
#ifndef AT_MINSIGSTKSZ
#define AT_MINSIGSTKSZ 51
#endif

/* Calls fn(arg) with the stack pointer at 'top', returning to the caller's
   stack after. rbp keeps the caller's stack pointer, and the unwind
   information says so, so that debuggers walk from the segment back to
   the caller. */
extern void
le_switch_call(void *arg, void (*fn)(void *), void *top);
/* global but hidden: link-time optimisation may compile its callers in
   another part than this asm */
__asm__(
    ".text\n"
    ".p2align 4\n"
    ".globl le_switch_call\n"
    ".hidden le_switch_call\n"
    ".type le_switch_call, @function\n"
    "le_switch_call:\n"
    ".cfi_startproc\n"
    "push %rbp\n"
    ".cfi_def_cfa_offset 16\n"
    ".cfi_offset %rbp, -16\n"
    "mov %rsp, %rbp\n"
    ".cfi_def_cfa_register %rbp\n"
    "mov %rdx, %rsp\n"
    "call *%rsi\n"
    "mov %rbp, %rsp\n"
    ".cfi_def_cfa_register %rsp\n"
    "pop %rbp\n"
    ".cfi_def_cfa_offset 8\n"
    "ret\n"
    ".cfi_endproc\n"
    ".size le_switch_call, .-le_switch_call\n");

/* Signals. The kernel runs a handler on the stack the thread is on unless
   the handler has SA_ONSTACK and the thread an alternate signal stack, and
   a segment has no room for one. As Go's runtime does (setsigstack), a
   handler installed without the flag is installed again with it: those
   there at start, and any installed since, at each collection. */

static pthread_key_t altstack_key;
static pthread_once_t altstack_key_once = PTHREAD_ONCE_INIT;

static void
altstack_free(void *mem)
{
    stack_t ss;
    /* only the stack given here: faulthandler may have put its own */
    if (sigaltstack(NULL, &ss) == 0 && ss.ss_sp == mem) {
        ss.ss_flags = SS_DISABLE;
        sigaltstack(&ss, NULL);
    }
    free(mem);
}

static void
altstack_key_make(void)
{
    if (pthread_key_create(&altstack_key, altstack_free) != 0)
        altstack_key = (pthread_key_t)-1;
}

static _Thread_local bool altstack_tried;

DEFINEFN void
le_signal_stack_init(void)
{
    stack_t ss;
    if (altstack_tried)
        return;
    altstack_tried = true;
    if (sigaltstack(NULL, &ss) != 0 || !(ss.ss_flags & SS_DISABLE))
        return; /* one is set already (faulthandler's, or the program's) */
    pthread_once(&altstack_key_once, altstack_key_make);
    if (altstack_key == (pthread_key_t)-1)
        return;
    /* faulthandler's size: the kernel's minimum for this processor where
       it says (0 before Linux 5.14) */
    ss.ss_size = getauxval(AT_MINSIGSTKSZ);
    ss.ss_size = ss.ss_size != 0 ? SIGSTKSZ + ss.ss_size : SIGSTKSZ * 2;
    ss.ss_sp = malloc(ss.ss_size);
    ss.ss_flags = 0;
    if (ss.ss_sp == NULL)
        return;
    if (sigaltstack(&ss, NULL) != 0) {
        free(ss.ss_sp);
        return;
    }
    pthread_setspecific(altstack_key, ss.ss_sp);
}

DEFINEFN void
le_signals_onstack(void)
{
    int sig;
    for (sig = 1; sig < NSIG; sig++) {
        struct sigaction sa;
        if (sigaction(sig, NULL, &sa) != 0 || (sa.sa_flags & SA_ONSTACK) ||
            sa.sa_handler == SIG_DFL || sa.sa_handler == SIG_IGN)
            continue;
        sa.sa_flags |= SA_ONSTACK;
        sigaction(sig, &sa, NULL);
    }
}

/* PyOS_setsig as CPython has it where it sets SA_ONSTACK */
static PyOS_sighandler_t
setsig_onstack(int sig, PyOS_sighandler_t handler)
{
    struct sigaction context, ocontext;
    context.sa_handler = handler;
    sigemptyset(&context.sa_mask);
    context.sa_flags = SA_ONSTACK;
    if (sigaction(sig, &context, &ocontext) == -1)
        return SIG_ERR;
    return ocontext.sa_handler;
}

/* whether PyOS_setsig installs handlers with SA_ONSTACK: tried on a
   signal left at its default, which it is given again */
static bool
setsig_sets_onstack(void)
{
    int sig;
    for (sig = 1; sig < NSIG; sig++) {
        struct sigaction before, after;
        bool on;
        if (sig == SIGKILL || sig == SIGSTOP ||
            sigaction(sig, NULL, &before) != 0 || before.sa_handler != SIG_DFL)
            continue;
        if (PyOS_setsig(sig, SIG_DFL) == SIG_ERR)
            continue;
        on =
            sigaction(sig, NULL, &after) == 0 && (after.sa_flags & SA_ONSTACK);
        sigaction(sig, &before, NULL);
        return on;
    }
    return true;
}

DEFINEFN void
le_signals_init(void)
{
    if (!setsig_sets_onstack())
        le_patch_entry((void *)PyOS_setsig, (void *)setsig_onstack);
    le_signals_onstack();
}

/* While compiled code runs on a segment: where its C calls run, and the
   segment's low mark (segments.h) */
static _Thread_local uintptr_t seg_c_sp
    __attribute__((tls_model("initial-exec")));
DEFINEVAR long le_seg_c_sp_at;

static char *
thread_pointer(void)
{
    char *tp;
    __asm__("mov %%fs:0, %0" : "=r"(tp));
    return tp;
}

#if ALL_CHECKS
/* the segments le_segment_test_call runs on, innermost first */
typedef struct test_segment_s {
    char *base, *top;
    struct test_segment_s *next;
} test_segment_t;
static _Thread_local test_segment_t *test_segments;

DEFINEFN bool
le_on_test_segment(char *p)
{
    test_segment_t *t;
    for (t = test_segments; t != NULL; t = t->next)
        if (p >= t->base && p < t->top)
            return true;
    return false;
}

DEFINEFN void
le_segment_test_call(void (*fn)(void *), void *arg, char *base, char *top)
{
    test_segment_t here = {base, top, test_segments};
    uintptr_t c_sp = seg_c_sp, sp;
    test_segments = &here;
    __asm__("mov %%rsp, %0" : "=r"(sp));
    /* below le_switch_call's own frame */
    seg_c_sp = (sp - 64) & ~(uintptr_t)15;
    le_switch_call(arg, fn, top);
    seg_c_sp = c_sp;
    test_segments = here.next;
}
#endif

#if LE_STACK_SEGMENTS
#include "Python/frames.h"
#include "Python/threadstate.h"
#include "Python/pyruntime.h"
#include "dispatcher.h"
#include "mechanisms/recursion.h"

#define SEGMENT_SIZE (8L << 20)
/* the least of a segment compiled calls run on before the next */
#define SEGMENT_RUN_MIN (64L << 10)

/* The low mark is the thread's c_stack_low (threadstate.h), which its
   calls' threshold follows: 0 until le_stack_init, so no stack pointer is
   below it. */
#define stack_low (le_thread_state_here.c_stack_low)
/* the stack the thread is on: its own, or a segment */
static _Thread_local char *stack_lo, *stack_hi;
/* how many calls on segments this thread is in */
static _Thread_local int segment_depth
    __attribute__((tls_model("initial-exec")));
/* this thread's free segment, or NULL */
static _Thread_local char *spare_segment;
#if LE_HAS_C_STACK_SOFT_LIMIT
/* the calls le_call_as_direct is making on the thread's stacks, innermost
   first */
static _Thread_local le_direct_entry_t *direct_entries
    __attribute__((tls_model("initial-exec")));
#endif

DEFINEVAR long le_stack_low_at;

static pthread_key_t spare_key;
static pthread_once_t spare_key_once = PTHREAD_ONCE_INIT;

static void
spare_free(void *segment)
{
    munmap(segment, SEGMENT_SIZE);
}

static void
spare_key_make(void)
{
    if (pthread_key_create(&spare_key, spare_free) != 0)
        spare_key = (pthread_key_t)-1;
}

/* the same for every thread, known once the module is loaded */
static void __attribute__((constructor))
stack_low_find(void)
{
    le_stack_low_at = (char *)&stack_low - thread_pointer();
}

DEFINEFN void
le_stack_init(void)
{
    pthread_attr_t attr;
    void *addr;
    size_t size, guard;
    if (stack_low != 0 || pthread_getattr_np(pthread_self(), &attr) != 0)
        return;
    if (pthread_attr_getstack(&attr, &addr, &size) == 0 &&
        pthread_attr_getguardsize(&attr, &guard) == 0 && size > guard) {
        stack_lo = (char *)addr + guard;
        stack_hi = (char *)addr + size;
        le_thread_stack_low_set((uintptr_t)stack_lo + (size - guard) / 2);
    }
    pthread_attr_destroy(&attr);
}

DEFINEFN bool
le_stack_on_segment(void)
{
    return segment_depth != 0;
}

DEFINEFN char *
le_stack_top(char *sp)
{
    return stack_hi != NULL && sp >= stack_lo && sp < stack_hi ? stack_hi
                                                               : NULL;
}

typedef struct {
    long (*fn)(long, long, long, long);
    long a, b, c, d;
    long result;
} segment_call_t;

static void
segment_run(void *arg)
{
    segment_call_t *call = arg;
    call->result = call->fn(call->a, call->b, call->c, call->d);
}

static char *
segment_take(void)
{
    char *s = spare_segment;
    if (s != NULL) {
        spare_segment = NULL;
        return s;
    }
    s = mmap(NULL, SEGMENT_SIZE, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_STACK, -1, 0);
    if (s == MAP_FAILED)
        return NULL;
    if (mprotect(s, sysconf(_SC_PAGESIZE), PROT_NONE) != 0) {
        munmap(s, SEGMENT_SIZE);
        return NULL;
    }
    return s;
}

static void
segment_give(char *s)
{
    if (spare_segment != NULL) {
        munmap(s, SEGMENT_SIZE);
        return;
    }
    spare_segment = s;
    pthread_once(&spare_key_once, spare_key_make);
    if (spare_key != (pthread_key_t)-1)
        pthread_setspecific(spare_key, s);
}

/* CPython's entry takes from the C count where it has one, or is charged
   on the soft limit where it measures the stack (eval_hook.c); the call it
   stands for takes nothing (mechanisms/recursion.h, LE_C_RECURSION_UNITS) */
#define ENTRY_C_UNITS 2

static long
call_on_segment(segment_call_t *call)
{
    uintptr_t low = stack_low;
    char *lo = stack_lo, *hi = stack_hi, *s, *base;
#if LE_HAS_C_STACK_SOFT_LIMIT
    PyThreadState *ts = PyThreadState_GET();
    uintptr_t saved[3];
    uintptr_t soft = *(uintptr_t *)((char *)ts + le_c_stack_soft_limit_at);
    long room = SEGMENT_SIZE; /* CPython hasn't set the limits yet */
    if (soft != 0)
        room = (long)((uintptr_t)__builtin_frame_address(0) - soft) +
               psyco_direct_calls_size(lo, hi, direct_entries);
#endif
    s = segment_take();
    if (s == NULL) {
        /* no memory for one: on this stack, as before */
        segment_run(call);
        return call->result;
    }
    base = s + sysconf(_SC_PAGESIZE);
    stack_lo = base;
    stack_hi = s + SEGMENT_SIZE;
#if LE_HAS_C_STACK_SOFT_LIMIT
    /* compiled calls on the segment take from the room too, so the next
       segment is taken where they have used half of it, or
       SEGMENT_RUN_MIN where it is less, so that a room C has nearly used
       up doesn't take a segment for every few levels */
    le_thread_stack_low_set((uintptr_t)stack_hi -
                            (room / 2 > SEGMENT_SIZE / 2  ? SEGMENT_SIZE / 2
                             : room / 2 < SEGMENT_RUN_MIN ? SEGMENT_RUN_MIN
                                                          : room / 2));
    le_c_stack_limits_set(ts, (uintptr_t)base, (uintptr_t)stack_hi, room,
                          saved);
#else
    le_thread_stack_low_set((uintptr_t)base + (stack_hi - base) / 2);
#endif
    segment_depth++;
    le_switch_call(call, segment_run, stack_hi);
    segment_depth--;
#if LE_HAS_C_STACK_SOFT_LIMIT
    le_c_stack_limits_put_back(ts, saved);
#endif
    le_thread_stack_low_set(low);
    stack_lo = lo;
    stack_hi = hi;
    segment_give(s);
    return call->result;
}

DEFINEFN long
le_call_as_direct(void *fn, long a, long b, long c, long d)
{
    segment_call_t call = {
        (long (*)(long, long, long, long))fn, a, b, c, d, 0};
#if LE_HAS_C_RECURSION_REMAINING || LE_HAS_C_STACK_SOFT_LIMIT
    PyThreadState *ts = PyThreadState_GET();
#endif
#if LE_HAS_C_RECURSION_REMAINING
    ts->c_recursion_remaining += ENTRY_C_UNITS;
#elif LE_HAS_C_STACK_SOFT_LIMIT
    uintptr_t *soft = (uintptr_t *)((char *)ts + le_c_stack_soft_limit_at);
    long charge = *soft != 0 ? le_c_entry_charge : 0;
    *soft -= charge;
#endif
    if ((uintptr_t)__builtin_frame_address(0) < stack_low)
        call_on_segment(&call);
    else {
#if LE_HAS_C_STACK_SOFT_LIMIT
        le_direct_entry_t entry = {direct_entries};
        direct_entries = &entry;
        segment_run(&call);
        direct_entries = entry.next;
#else
        segment_run(&call);
#endif
    }
#if LE_HAS_C_RECURSION_REMAINING
    ts->c_recursion_remaining -= ENTRY_C_UNITS;
#elif LE_HAS_C_STACK_SOFT_LIMIT
    *soft += charge;
#endif
    return call.result;
}
#endif /* LE_STACK_SEGMENTS */

static void __attribute__((constructor))
seg_words_find(void)
{
    le_seg_c_sp_at = (char *)&seg_c_sp - thread_pointer();
}
