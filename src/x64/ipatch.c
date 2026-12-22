/* Replacing a C function at its entry (ipatch.h).

   The entry's first five bytes become 'jmp rel32' to a stub. The stub is
   mapped within 2 GB of the entry, and goes on to the replacement through
   patch_call.

   Why five bytes and not a 14-byte absolute jump: some functions are
   shorter than 14 bytes. And compilers put a function's cold part
   elsewhere and jump back into it, as near as 9 bytes from the entry
   (PyFrame_GetBack, PyThreadState_GetFrame). Nothing jumps into the
   first five bytes.

   The instructions in those five bytes are copied into the stub, in front
   of a jump back to the instruction after them. Running the copy runs the
   original.

   Only instructions seen at function entries can be moved:
   - a RIP-relative address or a rel32 target is refitted to its new place;
   - a short jump is widened to rel32;
   - a call becomes a push of the original's return address and a jump, so
     the stub is never a return address.
   Anything else, an indirect call, or a branch back into the moved bytes,
   refuses the patch.

   The entry's page is made writable for the write. It stays executable,
   as other threads may be running other code in it. The five bytes go in
   as one 8-byte store when they share an aligned word. */
#include "ipatch.h"
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/* jmp rel32 */
#define ENTRY_JUMP 5
/* An x64 instruction is at most 15 bytes */
#define LONGEST_INSTRUCTION 15
/* The moved code at its largest: two instructions covering the five
   bytes, a short jump among them widened by 4 bytes, and the jump back */
#define MOVED_MAX (2 * LONGEST_INSTRUCTION + 4 + ENTRY_JUMP)
/* The stub's head: push [rip+6] (the replacement's address), jmp [rip+8]
   (patch_call's address), then those two addresses */
#define STUB_HEAD 28
/* endbr64, so the moved code can be called indirectly where indirect
   branch tracking is on */
#define ENDBR64_SIZE 4
#define STUB_ALIGN 16
#define STUB_SIZE                                                             \
    ((STUB_HEAD + ENDBR64_SIZE + MOVED_MAX + STUB_ALIGN - 1) &                \
     ~(STUB_ALIGN - 1))
/* How far a stub may be from the entry: rel32 reaches 2 GB, and both ends
   of the stub's page must be in reach */
#define STUB_REACH (1L << 30)
/* How far apart the places tried for a stub page are */
#define STUB_SEARCH_STEP (1L << 24)

/* Calls the replacement whose address the stub pushed, keeping every
   register but rax.

   Why keep them: a caller that calls the original directly may know
   which scratch registers it leaves alone, and keep values in them across
   the call. The replacement is an ordinary C function and would change
   them.

   When it matters: calls are direct in a libpython built with LTO or
   -fno-semantic-interposition (python.org's optimised builds, Fedora's),
   and in a Python built without --enable-shared. In a plain shared
   libpython, like pyenv's default, every call goes through the PLT, so
   no caller can count on any register and this protects nothing.

   This is here rather than in the stub so that unwinding finds it in a
   loaded object, with its frame described. The replacement's address is
   moved below the caller's saved rbp, so the frame-pointer chain goes from
   here straight to the caller. */
extern const char patch_call[] __attribute__((visibility("hidden")));
__asm__(
    ".text\n"
    ".p2align 4\n"
    ".globl patch_call\n"
    ".hidden patch_call\n"
    ".type patch_call, @function\n"
    "patch_call:\n"
    ".cfi_startproc\n"
    ".cfi_def_cfa %rsp, 16\n" /* the replacement's address on top */
    "endbr64\n"
    "push (%rsp)\n"
    ".cfi_def_cfa_offset 24\n"
    "mov %rbp, 8(%rsp)\n"
    ".cfi_offset %rbp, -16\n"
    "lea 8(%rsp), %rbp\n"
    ".cfi_def_cfa %rbp, 16\n"
    "push %rdi\n push %rsi\n push %rdx\n push %rcx\n"
    "push %r8\n push %r9\n push %r10\n push %r11\n"
    "and $-16, %rsp\n"
    "sub $256, %rsp\n"
    "movdqu %xmm0, 0(%rsp)\n movdqu %xmm1, 16(%rsp)\n"
    "movdqu %xmm2, 32(%rsp)\n movdqu %xmm3, 48(%rsp)\n"
    "movdqu %xmm4, 64(%rsp)\n movdqu %xmm5, 80(%rsp)\n"
    "movdqu %xmm6, 96(%rsp)\n movdqu %xmm7, 112(%rsp)\n"
    "movdqu %xmm8, 128(%rsp)\n movdqu %xmm9, 144(%rsp)\n"
    "movdqu %xmm10, 160(%rsp)\n movdqu %xmm11, 176(%rsp)\n"
    "movdqu %xmm12, 192(%rsp)\n movdqu %xmm13, 208(%rsp)\n"
    "movdqu %xmm14, 224(%rsp)\n movdqu %xmm15, 240(%rsp)\n"
    "call *-8(%rbp)\n"
    "movdqu 0(%rsp), %xmm0\n movdqu 16(%rsp), %xmm1\n"
    "movdqu 32(%rsp), %xmm2\n movdqu 48(%rsp), %xmm3\n"
    "movdqu 64(%rsp), %xmm4\n movdqu 80(%rsp), %xmm5\n"
    "movdqu 96(%rsp), %xmm6\n movdqu 112(%rsp), %xmm7\n"
    "movdqu 128(%rsp), %xmm8\n movdqu 144(%rsp), %xmm9\n"
    "movdqu 160(%rsp), %xmm10\n movdqu 176(%rsp), %xmm11\n"
    "movdqu 192(%rsp), %xmm12\n movdqu 208(%rsp), %xmm13\n"
    "movdqu 224(%rsp), %xmm14\n movdqu 240(%rsp), %xmm15\n"
    "lea -72(%rbp), %rsp\n"
    "pop %r11\n pop %r10\n pop %r9\n pop %r8\n"
    "pop %rcx\n pop %rdx\n pop %rsi\n pop %rdi\n"
    "lea 8(%rsp), %rsp\n"
    "pop %rbp\n"
    ".cfi_def_cfa %rsp, 8\n"
    ".cfi_restore %rbp\n"
    "ret\n"
    ".cfi_endproc\n"
    ".size patch_call, .-patch_call\n");

/* One decoded instruction */
typedef struct {
    int length;
    /* Where its rel32 or RIP-relative disp32 is, or -1 */
    int rel32_at;
    /* The rel32 is a branch target, not data */
    bool branch;
    /* A jmp or jcc rel8 */
    bool short_jump;
    /* The next instruction isn't run after it */
    bool ends;
    bool call;
} Instruction;

/* Decodes the instruction at 'p'. False if it isn't one this file can
   move. */
static bool
decode(const unsigned char *p, Instruction *in)
{
    int i = 0, operand_size = 4, immediate = 0;
    bool rex_w = false, has_modrm = false;
    unsigned char op;
    in->rel32_at = -1;
    in->branch = in->short_jump = in->ends = in->call = false;
    /* prefixes: operand size, rep, fs, gs */
    for (;; i++) {
        if (p[i] == 0x66) {
            operand_size = 2;
        }
        else if (p[i] != 0xf2 && p[i] != 0xf3 && p[i] != 0x64 &&
                 p[i] != 0x65) {
            break;
        }
        if (i == 4) {
            return false;
        }
    }
    if ((p[i] & 0xf0) == 0x40) {
        rex_w = (p[i++] & 8) != 0;
    }
    op = p[i++];
    if (op == 0x0f) {
        unsigned char op2 = p[i++];
        if (op2 >= 0x80 && op2 <= 0x8f) { /* jcc rel32 */
            in->rel32_at = i;
            in->branch = true;
            i += 4;
        }
        else if (op2 == 0x1e || op2 == 0x1f || (op2 >= 0x40 && op2 <= 0x4f) ||
                 (op2 >= 0x90 && op2 <= 0x9f) ||
                 (op2 >= 0x10 && op2 <= 0x17) ||
                 (op2 >= 0x28 && op2 <= 0x2f) || op2 == 0x57 || op2 == 0x6e ||
                 op2 == 0x6f || op2 == 0x7e || op2 == 0x7f || op2 == 0xaf ||
                 op2 == 0xb6 || op2 == 0xb7 || op2 == 0xbe || op2 == 0xbf ||
                 op2 == 0xd6 || op2 == 0xef) {
            /* endbr64, nop, cmov, set, SSE moves, imul, movzx, movsx */
            has_modrm = true;
        }
        else if (op2 == 0xba) { /* bt, bts, btr, btc r/m, imm8 */
            has_modrm = true;
            immediate = 1;
        }
        else {
            return false;
        }
    }
    else if ((op & 0xf0) == 0x50 || op == 0x90) { /* push, pop, nop */
    }
    else if (op == 0xc3) { /* ret */
        in->ends = true;
    }
    else if (op == 0xe8 || op == 0xe9) { /* call, jmp rel32 */
        in->rel32_at = i;
        in->branch = true;
        in->ends = op == 0xe9;
        in->call = op == 0xe8;
        i += 4;
    }
    else if (op == 0xeb || (op >= 0x70 && op <= 0x7f)) { /* jmp, jcc rel8 */
        if (i != 1) {
            return false; /* prefixed */
        }
        in->short_jump = true;
        in->ends = op == 0xeb;
        i += 1;
    }
    else if ((op & 0xf8) == 0xb8) { /* mov reg, imm */
        immediate = rex_w ? 8 : operand_size;
    }
    else if (op < 0x40 && (op & 7) <= 3) { /* add ... cmp, r/m forms */
        has_modrm = true;
    }
    else if (op < 0x40 && (op & 7) == 4) { /* add ... cmp al, imm8 */
        immediate = 1;
    }
    else if (op < 0x40 && (op & 7) == 5) { /* add ... cmp eax, imm */
        immediate = operand_size;
    }
    else if (op == 0x63 || (op >= 0x84 && op <= 0x8b) || op == 0x8d ||
             op == 0xd1 || op == 0xd3) {
        has_modrm = true; /* movsxd, test, xchg, mov, lea, shifts */
    }
    else if (op == 0x80 || op == 0x83 || op == 0xc0 || op == 0xc1 ||
             op == 0xc6 || op == 0x6b) {
        has_modrm = true;
        immediate = 1;
    }
    else if (op == 0x81 || op == 0xc7 || op == 0x69) {
        has_modrm = true;
        immediate = operand_size;
    }
    else if (op == 0xa8) { /* test al, imm8 */
        immediate = 1;
    }
    else if (op == 0xa9) { /* test eax, imm */
        immediate = operand_size;
    }
    else if (op == 0xf6 || op == 0xf7) { /* test r/m, imm, or not, neg... */
        has_modrm = true;
        if (((p[i] >> 3) & 7) <= 1) {
            immediate = op == 0xf6 ? 1 : operand_size;
        }
    }
    else if (op == 0xff) { /* inc, dec, push, or an indirect call or jump */
        int kind = (p[i] >> 3) & 7;
        has_modrm = true;
        in->ends = kind == 4 || kind == 5;
        if (kind == 2 || kind == 3) {
            return false; /* an indirect call */
        }
    }
    else {
        return false;
    }
    if (has_modrm) {
        unsigned char modrm = p[i++];
        int mod = modrm >> 6, rm = modrm & 7;
        if (mod != 3 && rm == 4) {
            if (mod == 0 && (p[i] & 7) == 5) {
                i += 4; /* a disp32 with no base */
            }
            i++; /* the SIB byte */
        }
        else if (mod == 0 && rm == 5) {
            in->rel32_at = i; /* RIP-relative */
            i += 4;
        }
        if (mod == 1) {
            i += 1;
        }
        else if (mod == 2) {
            i += 4;
        }
    }
    in->length = i + immediate;
    return true;
}

static int32_t
read32(const unsigned char *p)
{
    int32_t v;
    memcpy(&v, p, 4);
    return v;
}

/* Writes at 'at' the rel32 that reaches 'target' from 'end', the end of
   its instruction. False if it's out of reach. */
static bool
put_rel32(unsigned char *at, const unsigned char *end, intptr_t target)
{
    intptr_t distance = target - (intptr_t)end;
    int32_t v = (int32_t)distance;
    if (v != distance) {
        return false;
    }
    memcpy(at, &v, 4);
    return true;
}

/* Moves the first instructions of 'fn' to 'out', at least ENTRY_JUMP
   bytes of them, followed by a jump back to the rest.

   Returns how many bytes were moved, or 0. A function that returns or
   jumps away within the first ENTRY_JUMP bytes is refused, as the jump
   wouldn't fit. */
static int
move_entry(const unsigned char *fn, unsigned char *out)
{
    intptr_t targets[ENTRY_JUMP];
    int target_count = 0, moved = 0, written = 0;
    Instruction in;
    while (moved < ENTRY_JUMP) {
        const unsigned char *p = fn + moved;
        if (!decode(p, &in) ||
            ((in.ends || in.call) && moved + in.length < ENTRY_JUMP)) {
            return 0;
        }
        if (in.call) {
            /* Push the original's own return address and jump. The callee
               then returns into the original, past the moved bytes, and
               the stub is never a return address.
               push imm32 (sign extended); mov dword [rsp+4], imm32;
               jmp rel32 */
            uint64_t back = (uint64_t)(uintptr_t)(p + in.length);
            uint32_t low = (uint32_t)back, high = (uint32_t)(back >> 32);
            out[written++] = 0x68;
            memcpy(out + written, &low, 4);
            written += 4;
            memcpy(out + written, "\xc7\x44\x24\x04", 4);
            written += 4;
            memcpy(out + written, &high, 4);
            written += 4;
            out[written++] = 0xe9;
            if (!put_rel32(
                    out + written, out + written + 4,
                    (intptr_t)(p + in.length) + read32(p + in.rel32_at))) {
                return 0;
            }
            written += 4;
            moved += in.length;
            break;
        }
        if (in.short_jump) {
            unsigned char op = p[0];
            intptr_t target = (intptr_t)(p + 2) + (signed char)p[1];
            if (op == 0xeb) {
                out[written++] = 0xe9;
            }
            else {
                out[written++] = 0x0f;
                out[written++] = 0x80 | (op & 0x0f);
            }
            if (!put_rel32(out + written, out + written + 4, target)) {
                return 0;
            }
            written += 4;
            targets[target_count++] = target;
        }
        else {
            memcpy(out + written, p, in.length);
            if (in.rel32_at >= 0) {
                intptr_t target =
                    (intptr_t)(p + in.length) + read32(p + in.rel32_at);
                if (!put_rel32(out + written + in.rel32_at,
                               out + written + in.length, target)) {
                    return 0;
                }
                if (in.branch) {
                    targets[target_count++] = target;
                }
            }
            written += in.length;
        }
        moved += in.length;
        if (in.ends) {
            break;
        }
    }
    for (int k = 0; k < target_count; k++) {
        if (targets[k] > (intptr_t)fn && targets[k] < (intptr_t)fn + moved) {
            return 0; /* a branch back into the moved bytes */
        }
    }
    if (!in.ends && !in.call) {
        out[written] = 0xe9;
        if (!put_rel32(out + written + 1, out + written + ENTRY_JUMP,
                       (intptr_t)fn + moved)) {
            return 0;
        }
    }
    return moved;
}

static bool
near(const void *a, const void *b)
{
    intptr_t distance = (intptr_t)a - (intptr_t)b;
    return distance > -STUB_REACH && distance < STUB_REACH;
}

/* Room for one stub near 'fn', or NULL */
static unsigned char *
stub_alloc(const void *fn)
{
    static unsigned char *page = NULL;
    static long left = 0;
    long page_size = sysconf(_SC_PAGESIZE);
    uintptr_t base = (uintptr_t)fn & ~(uintptr_t)(page_size - 1);
    if (page == NULL || left < STUB_SIZE || !near(page, fn)) {
        page = NULL;
        for (long step = 0; page == NULL && step < STUB_REACH;
             step += STUB_SEARCH_STEP) {
            for (int side = -1; side <= 1; side += 2) {
                void *hint = (void *)(base + side * step);
                unsigned char *p =
                    mmap(hint, page_size, PROT_READ | PROT_WRITE | PROT_EXEC,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                if (p == MAP_FAILED) {
                    continue;
                }
                if (near(p, fn) && near(p + page_size, fn)) {
                    page = p;
                    left = page_size;
                    break;
                }
                munmap(p, page_size);
            }
        }
        if (page == NULL) {
            return NULL;
        }
    }
    left -= STUB_SIZE;
    return page + left;
}

static bool
write_entry(unsigned char *fn, const unsigned char jump[ENTRY_JUMP])
{
    long page_size = sysconf(_SC_PAGESIZE);
    uintptr_t start = (uintptr_t)fn & ~(uintptr_t)(page_size - 1);
    uintptr_t end = ((uintptr_t)fn + ENTRY_JUMP + page_size - 1) &
                    ~(uintptr_t)(page_size - 1);
    uintptr_t offset = (uintptr_t)fn & (sizeof(uint64_t) - 1);
    if (mprotect((void *)start, end - start,
                 PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        return false;
    }
    if (offset + ENTRY_JUMP <= sizeof(uint64_t)) {
        uint64_t *word = (uint64_t *)((uintptr_t)fn - offset);
        uint64_t v = *word;
        memcpy((unsigned char *)&v + offset, jump, ENTRY_JUMP);
        __atomic_store_n(word, v, __ATOMIC_SEQ_CST);
    }
    else {
        memcpy(fn, jump, ENTRY_JUMP);
    }
    mprotect((void *)start, end - start, PROT_READ | PROT_EXEC);
    return true;
}

void *
patch_entry(void *fn, void *by)
{
    static const unsigned char endbr64[ENDBR64_SIZE] = {0xf3, 0x0f, 0x1e,
                                                        0xfa};
    static const unsigned char head[12] = {0xff, 0x35, 6, 0, 0, 0,
                                           0xff, 0x25, 8, 0, 0, 0};
    const void *call = patch_call;
    unsigned char *stub, *moved, jump[ENTRY_JUMP];
    if ((stub = stub_alloc(fn)) == NULL) {
        return NULL;
    }
    moved = stub + STUB_HEAD;
    memcpy(moved, endbr64, ENDBR64_SIZE);
    if (move_entry(fn, moved + ENDBR64_SIZE) == 0) {
        return NULL; /* the stub's room is left unused */
    }
    memcpy(stub, head, sizeof(head));
    memcpy(stub + sizeof(head), &by, sizeof(by));
    memcpy(stub + sizeof(head) + sizeof(by), &call, sizeof(call));
    jump[0] = 0xe9;
    if (!put_rel32(jump + 1, (unsigned char *)fn + ENTRY_JUMP,
                   (intptr_t)stub) ||
        !write_entry(fn, jump)) {
        return NULL;
    }
    return moved;
}
