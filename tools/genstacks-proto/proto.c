/* Prototype (do not merge): generators on their own stacks, with the
   switch LeJIT's compiled code would use. Compiled code spills its live
   registers before any call (Psyco's convention), so the consumer and the
   generator body here are written in assembly the same way, and a switch
   saves nothing but the stack pointer.

   ./proto items N [ccall|ccall-direct]   N items of one generator
   ./proto memory N SIZE                  N paused generators, SIZE-byte segments
   ./proto chain N DEPTH                  one item through DEPTH nested frames
   ./proto signals N                      items while SIGALRM fires 10,000 times a second */
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <unistd.h>

/* the generator's header: what LeJIT's handle would point to */
typedef struct gen {
    void *sp;          /* 0: its stack pointer while paused */
    void *consumer_sp; /* 8: the consumer's while it runs; C calls run below it */
    long state;        /* 16: 0 paused, 1 running, 2 finished */
    void *link;        /* 24: the frame link it had (the consumer's run) */
    long depth;        /* 32: levels on its stack, for the recursion count */
    char *seg;         /* 40 */
    long size;         /* 48 */
    long n;            /* 56: the body's argument */
    void *ip;          /* 64: where it resumes (the jmp switch) */
} gen_t;

void *frame_link;     /* stands in for the thread's run link */
long recursion_count; /* stands in for the thread's recursion count */
void *c_stack_sp;     /* where a C call from a segment runs */
long c_calls;

long noop_c(long x) { c_calls++; return x + 1; }

/* le_resume(gen) -> rax: the value yielded, or -1 at the end */
/* le_yield(gen in rdi, value in rax) */
/* le_c_switch(fn in rax, arg in rdi): calls fn on the thread's stack */
__asm__(
    ".text\n"
    ".globl le_resume\n"
    "le_resume:\n"
    "  cmpq $0, 16(%rdi)\n"
    "  jne 1f\n"
    "  movq $1, 16(%rdi)\n"
    "  movq frame_link(%rip), %rax\n"
    "  movq %rax, 24(%rdi)\n"
    "  movq %rdi, frame_link(%rip)\n"
    "  movq 32(%rdi), %rax\n"
    "  addq %rax, recursion_count(%rip)\n"
    "  movq %rsp, 8(%rdi)\n"
    "  movq %rsp, c_stack_sp(%rip)\n"
    "  movq 0(%rdi), %rsp\n"
    "  ret\n"
    "1: movq $-2, %rax\n"
    "  ret\n"
    ".globl le_yield\n"
    "le_yield:\n"
    "  movq %rsp, 0(%rdi)\n"
    "  movq $0, 16(%rdi)\n"
    "  movq 24(%rdi), %rcx\n"
    "  movq %rcx, frame_link(%rip)\n"
    "  movq 32(%rdi), %rcx\n"
    "  subq %rcx, recursion_count(%rip)\n"
    "  movq 8(%rdi), %rsp\n"
    "  ret\n"
    ".globl le_finish\n"
    "le_finish:\n" /* the stub a generator's outermost frame returns into */
    "  movq $2, 16(%rdi)\n"
    "  movq 24(%rdi), %rcx\n"
    "  movq %rcx, frame_link(%rip)\n"
    "  movq 32(%rdi), %rcx\n"
    "  subq %rcx, recursion_count(%rip)\n"
    "  movq 8(%rdi), %rsp\n"
    "  movq $-1, %rax\n"
    "  ret\n"
    ".globl le_c_switch\n"
    "le_c_switch:\n"
    "  movq %rsp, %r11\n"
    "  movq c_stack_sp(%rip), %rsp\n"
    "  andq $-16, %rsp\n"
    "  pushq %r11\n"
    "  subq $8, %rsp\n"
    "  call *%rax\n"
    "  movq 8(%rsp), %rsp\n"
    "  ret\n"
    /* body: for i in range(n): yield i  (frame: i, gen) */
    ".globl body_plain\n"
    "body_plain:\n"
    "  subq $16, %rsp\n"
    "  movq %rdi, 8(%rsp)\n"
    "  movq $0, 0(%rsp)\n"
    "2: movq 8(%rsp), %rdi\n"
    "  movq 0(%rsp), %rax\n"
    "  cmpq 56(%rdi), %rax\n"
    "  jge 3f\n"
    "  incq 0(%rsp)\n"
    "  call le_yield\n"
    "  jmp 2b\n"
    "3: addq $16, %rsp\n"
    "  jmp le_finish\n"
    /* the same, with one C call an item through the switch */
    ".globl body_ccall\n"
    "body_ccall:\n"
    "  subq $16, %rsp\n"
    "  movq %rdi, 8(%rsp)\n"
    "  movq $0, 0(%rsp)\n"
    "2: movq 8(%rsp), %rdi\n"
    "  movq 0(%rsp), %rax\n"
    "  cmpq 56(%rdi), %rax\n"
    "  jge 3f\n"
    "  movq %rax, %rdi\n"
    "  leaq noop_c(%rip), %rax\n"
    "  call le_c_switch\n"
    "  movq %rax, 0(%rsp)\n"
    "  movq 8(%rsp), %rdi\n"
    "  call le_yield\n"
    "  jmp 2b\n"
    "3: addq $16, %rsp\n"
    "  jmp le_finish\n"
    /* the same, calling C directly on the segment (the baseline) */
    ".globl body_cdirect\n"
    "body_cdirect:\n"
    "  subq $16, %rsp\n"
    "  movq %rdi, 8(%rsp)\n"
    "  movq $0, 0(%rsp)\n"
    "2: movq 8(%rsp), %rdi\n"
    "  movq 0(%rsp), %rax\n"
    "  cmpq 56(%rdi), %rax\n"
    "  jge 3f\n"
    "  movq %rax, %rdi\n"
    "  call noop_c\n"
    "  movq %rax, 0(%rsp)\n"
    "  movq 8(%rsp), %rdi\n"
    "  call le_yield\n"
    "  jmp 2b\n"
    "3: addq $16, %rsp\n"
    "  jmp le_finish\n"
    /* the switch with balanced returns: resume jumps in, a yield jumps
       out and returns from the consumer's own call */
    ".globl le_resume2\n"
    "le_resume2:\n"
    "  cmpq $0, 16(%rdi)\n"
    "  jne 1f\n"
    "  movq $1, 16(%rdi)\n"
    "  movq frame_link(%rip), %rax\n"
    "  movq %rax, 24(%rdi)\n"
    "  movq %rdi, frame_link(%rip)\n"
    "  movq 32(%rdi), %rax\n"
    "  addq %rax, recursion_count(%rip)\n"
    "  movq %rsp, 8(%rdi)\n"
    "  movq %rsp, c_stack_sp(%rip)\n"
    "  movq 0(%rdi), %rsp\n"
    "  jmp *64(%rdi)\n"
    "1: movq $-2, %rax\n"
    "  ret\n"
    ".globl le_yield2\n"
    "le_yield2:\n"
    "  movq %rsp, 0(%rdi)\n"
    "  movq $0, 16(%rdi)\n"
    "  movq 24(%rdi), %rcx\n"
    "  movq %rcx, frame_link(%rip)\n"
    "  movq 32(%rdi), %rcx\n"
    "  subq %rcx, recursion_count(%rip)\n"
    "  movq 8(%rdi), %rsp\n"
    "  ret\n"
    ".globl body_jmp\n"
    "body_jmp:\n"
    "  subq $16, %rsp\n"
    "  movq %rdi, 8(%rsp)\n"
    "  movq $0, 0(%rsp)\n"
    "2: movq 8(%rsp), %rdi\n"
    "  movq 0(%rsp), %rax\n"
    "  cmpq 56(%rdi), %rax\n"
    "  jge 3f\n"
    "  incq 0(%rsp)\n"
    "  leaq 2b(%rip), %rcx\n"
    "  movq %rcx, 64(%rdi)\n"
    "  jmp le_yield2\n"
    "3: addq $16, %rsp\n"
    "  jmp le_finish\n"
    ".globl body_jmp_ccall\n"
    "body_jmp_ccall:\n"
    "  subq $16, %rsp\n"
    "  movq %rdi, 8(%rsp)\n"
    "  movq $0, 0(%rsp)\n"
    "2: movq 8(%rsp), %rdi\n"
    "  movq 0(%rsp), %rax\n"
    "  cmpq 56(%rdi), %rax\n"
    "  jge 3f\n"
    "  movq %rax, %rdi\n"
    "  leaq noop_c(%rip), %rax\n"
    "  call le_c_switch\n"
    "  movq %rax, 0(%rsp)\n"
    "  movq 8(%rsp), %rdi\n"
    "  leaq 2b(%rip), %rcx\n"
    "  movq %rcx, 64(%rdi)\n"
    "  jmp le_yield2\n"
    "3: addq $16, %rsp\n"
    "  jmp le_finish\n"
    ".globl consume2\n"
    "consume2:\n"
    "  pushq %rbx\n"
    "  pushq %r12\n"
    "  subq $8, %rsp\n"
    "  movq %rdi, %rbx\n"
    "  xorl %r12d, %r12d\n"
    "4: movq %rbx, %rdi\n"
    "  call le_resume2\n"
    "  cmpq $-1, %rax\n"
    "  je 5f\n"
    "  addq %rax, %r12\n"
    "  jmp 4b\n"
    "5: movq %r12, %rax\n"
    "  addq $8, %rsp\n"
    "  popq %r12\n"
    "  popq %rbx\n"
    "  ret\n"
    /* consumer: t = 0; for x in g: t += x  -> rax (callee-saved kept for C) */
    ".globl consume\n"
    "consume:\n"
    "  pushq %rbx\n"
    "  pushq %r12\n"
    "  subq $8, %rsp\n"
    "  movq %rdi, %rbx\n"
    "  xorl %r12d, %r12d\n"
    "4: movq %rbx, %rdi\n"
    "  call le_resume\n"
    "  cmpq $-1, %rax\n"
    "  je 5f\n"
    "  addq %rax, %r12\n"
    "  jmp 4b\n"
    "5: movq %r12, %rax\n"
    "  addq $8, %rsp\n"
    "  popq %r12\n"
    "  popq %rbx\n"
    "  ret\n");
extern void body_plain(void), body_ccall(void), body_cdirect(void), body_jmp(void), body_jmp_ccall(void);
extern long consume2(gen_t *g);
extern long consume(gen_t *g);
extern long le_resume(gen_t *g);

/* Segments of exact sizes, by size class (16-byte steps), carved from
   1 MiB chunks: one mapping per chunk, no guard page. */
#define CHUNK (1L << 20)
#define CLASSES 256
static char *chunk_next, *chunk_end;
static void *free_list[CLASSES];
static char *
seg_alloc(long size)
{
    long cls = (size + 15) / 16;
    char *s;
    if (cls < CLASSES && free_list[cls] != NULL) {
        s = free_list[cls];
        free_list[cls] = *(void **)s;
        return s;
    }
    size = cls * 16;
    if (chunk_next == NULL || chunk_end - chunk_next < size) {
        chunk_next = mmap(NULL, CHUNK, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        chunk_end = chunk_next + CHUNK;
    }
    s = chunk_next;
    chunk_next += size;
    return s;
}
static void
seg_free(char *s, long size)
{
    long cls = (size + 15) / 16;
    *(void **)s = free_list[cls];
    free_list[cls] = s;
}

/* a generator whose segment holds the header and the body's frame */
static gen_t *
gen_new(void (*body)(void), long n, long seg_size)
{
    char *seg = seg_alloc(seg_size);
    gen_t *g = (gen_t *)seg; /* header at the low end; stack grows to it */
    void **top = (void **)(seg + seg_size);
    g->seg = seg;
    g->size = seg_size;
    g->state = 0;
    g->depth = 1;
    g->n = n;
    /* first resume returns into a stub that loads rdi and enters the body */
    *--top = (void *)body;
    g->sp = top;
    return g;
}

static long
rss_kib(void)
{
    long pages = 0, rss = 0;
    FILE *f = fopen("/proc/self/statm", "r");
    if (f && fscanf(f, "%ld %ld", &pages, &rss) != 2)
        rss = 0;
    if (f)
        fclose(f);
    return rss * (sysconf(_SC_PAGESIZE) / 1024);
}

static volatile long signals_seen;
static void
on_alarm(int sig)
{
    (void)sig;
    signals_seen++;
}

static void
altstack_install(void)
{
    stack_t ss;
    unsigned long min = getauxval(AT_MINSIGSTKSZ);
    ss.ss_size = SIGSTKSZ + (min ? min : 0);
    ss.ss_sp = malloc(ss.ss_size);
    ss.ss_flags = 0;
    if (sigaltstack(&ss, NULL) != 0)
        perror("sigaltstack");
}

/* The body's first instruction expects rdi = gen; a fresh segment's
   first ret lands on the body with rdi still the gen le_resume got. */

int
main(int argc, char **argv)
{
    const char *what = argc > 1 ? argv[1] : "items";
    long n = argc > 2 ? atol(argv[2]) : 1000000;
    if (!strcmp(what, "items")) {
        const char *mode = argc > 3 ? argv[3] : "plain";
        void (*body)(void) = !strcmp(mode, "ccall")          ? body_ccall
                             : !strcmp(mode, "ccall-direct") ? body_cdirect
                                                             : body_plain;
        /* exact: header 64 + body frame 16 + return addresses 16, and a
           direct C call's own room only in the direct mode */
        long size = !strcmp(mode, "ccall-direct") ? 4096 : 128;
        gen_t *g = gen_new(body, n, size);
        long t;
        if (!strcmp(mode, "jmp") || !strcmp(mode, "jmp-ccall")) {
            g->ip = !strcmp(mode, "jmp") ? (void *)body_jmp : (void *)body_jmp_ccall;
            g->sp = (char *)g->sp + 8; /* no return address for the entry */
            t = consume2(g);
        }
        else
            t = consume(g);
        printf("%ld %ld\n", t, c_calls);
        seg_free(g->seg, g->size);
    }
    else if (!strcmp(what, "memory")) {
        long size = argc > 3 ? atol(argv[3]) : 128, i;
        long before = rss_kib();
        gen_t **gs = malloc(n * sizeof *gs);
        for (i = 0; i < n; i++) {
            gs[i] = gen_new(body_plain, 10, size);
            if (le_resume(gs[i]) != 0) /* paused at its first yield */
                abort();
        }
        printf("%ld paused, %ld-byte segments: %.0f bytes each\n", n, size,
               (rss_kib() - before) * 1024.0 / n);
    }
    else if (!strcmp(what, "signals")) {
        struct sigaction sa;
        struct itimerval it = {{0, 100}, {0, 100}};
        long t = 0, rounds = 0;
        altstack_install();
        memset(&sa, 0, sizeof sa);
        sa.sa_handler = on_alarm;
        sa.sa_flags = getenv("NO_ONSTACK") ? SA_RESTART : SA_ONSTACK | SA_RESTART;
        sigaction(SIGALRM, &sa, NULL);
        setitimer(ITIMER_REAL, &it, NULL);
        while (signals_seen < 10000) {
            gen_t *g = gen_new(body_plain, n, 128);
            t += consume(g);
            seg_free(g->seg, g->size);
            rounds++;
        }
        printf("%ld signals over %ld generators of 128-byte segments, sum %ld (expected %ld)\n",
               signals_seen, rounds, t, rounds * (n * (n - 1) / 2));
    }
    return 0;
}
