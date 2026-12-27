/* SPDX-License-Identifier: GPL-2.0-only */
/* Initial static Linux/amd64 process. There is no ELF interpreter here.
   A static PIE, if used, must contain its own startup relocation code. */
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "arch.h"
#include "runtime.h"
#include "vfs.h"
#include "kernel.h"
#include "string.h"

#define MIB (1024UL * 1024UL)
#define USER_LOW (4 * MIB)
#define IMAGE_END (16 * MIB)
#define USER_END (96 * MIB)
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

extern uint32_t bash_bytes;
extern _Noreturn void enter_user(uintptr_t ip, uintptr_t sp);

struct elf_header {
    uint8_t ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};

struct program_header {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
};

_Static_assert(sizeof(struct elf_header) == 64, "ELF64 header size");
_Static_assert(sizeof(struct program_header) == 56, "ELF64 phdr size");
_Static_assert(sizeof(struct regs) == 128 && offsetof(struct regs, rsp) == 72,
               "syscall stack layout");

enum { ET_EXEC = 2, ET_DYN = 3, EM_X86_64 = 62, PT_LOAD = 1, PT_INTERP = 3, PF_X = 1 };

static uintptr_t stack_string(uintptr_t *sp, const char *s) {
    size_t size = strlen(s) + 1;
    *sp -= size;
    memcpy((void *)*sp, s, size);
    return *sp;
}

/* Populate glibc's startup bytes. The timestamp fallback provides no
   cryptographic entropy on machines without a hardware RNG. */
static uint64_t startup_word(uint32_t cpu_ecx) {
    if (cpu_ecx & (1u << 30)) {
        for (int i = 0; i < 10; ++i) {
            uint64_t value;
            unsigned char ok;
            __asm__ volatile ("rdrand %0; setc %1" : "=r"(value), "=qm"(ok));
            if (ok) return value;
        }
    }
    uint32_t low, high;
    __asm__ volatile ("rdtsc" : "=a"(low), "=d"(high));
    return ((uint64_t)high << 32) | low;
}

int start_bash(void) {
    static const char *const args[] = {
        "bash", "--noprofile", "--norc", "--noediting", "-i", NULL
    };
    static const char *const env[] = {
        "HOME=/root", "PATH=/bin:/usr/bin", "TERM=dumb",
        "HISTFILE=/dev/null", "LC_ALL=C", "PS1=root@usherb:\\w# ",
        "PS2=> ", "USER=root", "SHELL=/bin/bash", NULL
    };
    return launch_bash(COUNT(args) - 1, args, env);
}

static uintptr_t initial_stack(uintptr_t entry, uintptr_t phdr, unsigned phnum,
                               unsigned argc, const char *const argv[],
                               const char *const env[]) {
    uintptr_t sp = USER_END;
    uintptr_t execfn = stack_string(&sp, "/bin/bash");
    /* Two bounded vectors, each including a NULL sentinel. */
    uintptr_t pointers[128];
    unsigned count = 0;
    for (unsigned i = 0; i < argc; ++i)
        pointers[count++] = stack_string(&sp, argv[i]);
    pointers[count++] = 0;
    for (unsigned i = 0; env[i]; ++i)
        pointers[count++] = stack_string(&sp, env[i]);
    pointers[count++] = 0;
    uintptr_t platform = stack_string(&sp, "x86_64");

    uint32_t eax = 1, ecx, edx;
    __asm__ volatile ("cpuid" : "+a"(eax), "=c"(ecx), "=d"(edx) :: "rbx");
    sp = (sp - 16) & ~15UL;
    uint64_t *random = (uint64_t *)sp;
    random[0] = startup_word(ecx);
    random[1] = startup_word(ecx);

    const uintptr_t auxv[] = {
        3, phdr, 4, sizeof(struct program_header), 5, phnum,  /* PHDR, PHENT, PHNUM */
        6, 4096, 7, 0, 8, 0, 9, entry,                     /* PAGESZ, BASE, FLAGS, ENTRY */
        11, 0, 12, 0, 13, 0, 14, 0,                       /* UID, EUID, GID, EGID */
        15, platform, 16, edx, 17, 100,                    /* PLATFORM, HWCAP, CLKTCK */
        23, 0, 25, sp, 26, 0, 31, execfn,                  /* SECURE, RANDOM, HWCAP2, EXECFN */
        0, 0
    };
    sp = (sp - sizeof(uintptr_t) - count * sizeof(uintptr_t) - sizeof(auxv)) & ~15UL;
    uintptr_t *out = (uintptr_t *)sp;
    *out++ = argc;
    memcpy(out, pointers, count * sizeof(uintptr_t));
    memcpy(out + count, auxv, sizeof(auxv));
    return sp;
}

static int fail(const char *reason) {
    console_write("Bash ELF: ");
    console_write(reason);
    console_putc('\n');
    return -1;
}

int launch_bash(unsigned argc, const char *const argv[], const char *const env[]) {
    /* The module was moved out of the way by the 32-bit bootstrap. */
    const uint8_t *image = (const uint8_t *)USER_END;
    const struct elf_header *h = (const struct elf_header *)image;
    size_t size = bash_bytes;
    if (!size) return fail("expected one module <= 8 MiB and a 256 MiB VM");
    if (size < sizeof(*h) || memcmp(h->ident, "\177ELF\002\001\001", 7) ||
        h->machine != EM_X86_64 || h->version != 1 || h->ehsize != sizeof(*h) ||
        (h->type != ET_EXEC && h->type != ET_DYN))
        return fail("expected an x86-64 executable");

    const size_t table_size = h->phnum * sizeof(struct program_header);
    if (!h->phnum || h->phnum > 128 || h->phentsize != sizeof(struct program_header) ||
        h->phoff > size || (h->phoff & 7) || table_size > size - h->phoff)
        return fail("bad program header table");
    const struct program_header *p = (const void *)(image + h->phoff);
    uintptr_t bias = h->type == ET_DYN ? USER_LOW : 0;
    uintptr_t phdr = 0;
    bool entry_valid = false;
    for (unsigned i = 0; i < h->phnum; ++i) {
        const struct program_header *s = &p[i];
        if (s->type == PT_INTERP) return fail("use a static Bash build");
        if (s->type != PT_LOAD) continue;
        if (s->filesz > s->memsz || s->offset > size ||
            s->filesz > size - s->offset || s->vaddr < USER_LOW - bias ||
            s->vaddr >= IMAGE_END - bias || s->memsz > IMAGE_END - bias - s->vaddr)
            return fail("segment outside image bounds");
        if (s->align > 1 && ((s->align & (s->align - 1)) ||
            ((s->vaddr + bias - s->offset) & (s->align - 1))))
            return fail("invalid segment alignment");
        for (unsigned j = 0; j < i; ++j) {
            if (p[j].type == PT_LOAD && s->memsz && p[j].memsz &&
                p[j].vaddr < s->vaddr + s->memsz && s->vaddr < p[j].vaddr + p[j].memsz)
                return fail("overlapping load segments");
        }
        if (h->phoff >= s->offset && h->phoff + table_size <= s->offset + s->filesz)
            phdr = bias + s->vaddr + h->phoff - s->offset;
        if ((s->flags & PF_X) && h->entry >= s->vaddr && h->entry - s->vaddr < s->filesz)
            entry_valid = true;
    }
    if (!entry_valid || !phdr) return fail("entry or PHDR is not loadable");

    runtime_init();
    vfs_exec();
    /* Zero all user-visible memory, including ELF BSS and bootloader data. */
    uintptr_t dst = USER_LOW, words = (USER_END - USER_LOW) / 8;
    __asm__ volatile ("rep stosq" : "+D"(dst), "+c"(words) : "a"(0UL) : "memory");
    for (unsigned i = 0; i < h->phnum; ++i) {
        if (p[i].type == PT_LOAD)
            memcpy((void *)(bias + p[i].vaddr), image + p[i].offset, p[i].filesz);
    }
    uintptr_t entry = h->entry + bias;
    enter_user(entry, initial_stack(entry, phdr, h->phnum, argc, argv, env));
}

static void hex(uintptr_t value) {
    console_write("0x");
    for (int shift = 60; shift >= 0; shift -= 4)
        console_putc("0123456789abcdef"[(value >> shift) & 15]);
}

_Noreturn void arch_fault(const uintptr_t *frame, uintptr_t cr2) {
    console_write("\nCPU fault vector="); hex(frame[0]);
    console_write(" error="); hex(frame[1]);
    console_write("\nrip="); hex(frame[2]);
    console_write(" cs="); hex(frame[3]);
    console_write(" rsp="); hex(frame[5]);
    if (frame[0] == 14) {
        console_write("\ncr2="); hex(cr2);
    }
    console_write("\nHalted.\n");
    machine_halt();
}
