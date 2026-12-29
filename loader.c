/* SPDX-License-Identifier: GPL-2.0-only */
/* Load Linux/amd64 executables and their optional ELF interpreter.
   Native builds also support Linux/i386 and its packaged interpreter. */
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "arch.h"
#ifdef USHERB_INSTALLER
#include "ide.h"
#endif
#include "packages.h"
#include "runtime.h"
#include "vfs.h"
#include "kernel.h"
#include "string.h"

#define MIB (1024UL * 1024UL)
#ifdef NATIVE_DESKTOP
#define USER_LOW (2 * MIB)
#define INTERP_LOW (92 * MIB)
#define IMAGE_END (96 * MIB)
#else
#define USER_LOW (4 * MIB)
#define INTERP_LOW (14 * MIB)
#define IMAGE_END (16 * MIB)
#endif
#define USER_END (196 * MIB)
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

extern uint32_t bash_bytes;
extern _Noreturn void enter_user(uintptr_t ip, uintptr_t sp);

struct __attribute__((packed)) elf_header {
    uint8_t ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};

struct __attribute__((packed)) program_header {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
};

_Static_assert(sizeof(struct elf_header) == 64, "ELF64 header size");
_Static_assert(sizeof(struct program_header) == 56, "ELF64 phdr size");
_Static_assert(sizeof(struct regs) == 160 && offsetof(struct regs, rsp) == 144 &&
               offsetof(struct regs, flags) == 136 && offsetof(struct regs, rip) == 120,
               "syscall stack layout");

enum {
    ET_EXEC = 2, ET_DYN = 3, EM_X86_64 = 62, PT_LOAD = 1, PT_INTERP = 3,
    PF_X = 1, PF_W = 2, PF_R = 4, PAGE = 4096,
    IMAGE_PAGES = (IMAGE_END - USER_LOW) / PAGE, MAPPED = 8,
#ifdef NATIVE_DESKTOP
    MAX_POINTERS = 512,
#else
    MAX_POINTERS = 128,
#endif
    ARG_BYTES = 128 * 1024,
    ENOENT = 2, E2BIG = 7, ENOEXEC = 8
};

struct elf {
    const uint8_t *image;
    const struct program_header *segments;
    unsigned count;
    uintptr_t bias, phdr, entry;
    const char *interp;
};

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
            __asm__ volatile ("rdrand %0; setc %1" : "=r"(value), "=qm"(ok) :: "cc");
            if (ok) return value;
        }
    }
    uint32_t low, high;
    __asm__ volatile ("rdtsc" : "=a"(low), "=d"(high));
    return ((uint64_t)high << 32) | low;
}

int start_init(void) {
#ifdef NATIVE_DESKTOP
    process_init();
#endif
    static const char *const args[] = { INIT_PATH, NULL };
    static const char *const env[] = {
        "HOME=/root", "PATH=/bin:/usr/bin", "TERM=dumb", "NO_COLOR=1",
        "HISTFILE=/dev/null", "LC_ALL=C", "PS1=root@usherb:\\w# ",
        "PS2=> ", "USER=root", "SHELL=/bin/bash",
        "PYTHONDONTWRITEBYTECODE=1", "PYTHON_BASIC_REPL=1", NULL
    };
    if (!pkg_exec(INIT_PATH)) return -ENOENT;
    return launch_program(INIT_PATH, COUNT(args) - 1, args, env);
}

static uintptr_t initial_stack(const char *path, const struct elf *program,
                               uintptr_t base, unsigned argc, const char *const argv[],
                               unsigned envc, const char *const env[], bool compat) {
    uintptr_t sp = USER_END;
    uintptr_t execfn = stack_string(&sp, path);
    uintptr_t pointers[MAX_POINTERS];
    unsigned count = argc + envc + 2;
    pointers[count - 1] = 0;
    for (unsigned i = envc; i-- > 0;)
        pointers[argc + 1 + i] = stack_string(&sp, env[i]);
    pointers[argc] = 0;
    for (unsigned i = argc; i-- > 0;)
        pointers[i] = stack_string(&sp, argv[i]);
    uintptr_t platform = stack_string(&sp, compat ? "i686" : "x86_64");

    uint32_t eax = 1, ecx, edx;
    __asm__ volatile ("cpuid" : "+a"(eax), "=c"(ecx), "=d"(edx) :: "rbx");
    sp = (sp - 16) & ~15UL;
    uint64_t *random = (uint64_t *)sp;
    random[0] = startup_word(ecx);
    random[1] = startup_word(ecx);

    uintptr_t uid = process_map_id(process_uid(), 0);
    uintptr_t gid = process_map_id(process_uid(), 1);
    const uintptr_t auxv[] = {
        3, program->phdr, 4, compat ? 32 : sizeof(struct program_header), 5, program->count,
        6, PAGE, 7, base, 8, 0, 9, program->entry,         /* PAGESZ, BASE, FLAGS, ENTRY */
        11, uid, 12, uid, 13, gid, 14, gid,                       /* UID, EUID, GID, EGID */
        15, platform, 16, edx, 17, 100,                    /* PLATFORM, HWCAP, CLKTCK */
        23, 0, 25, sp, 26, 0, 31, execfn,                  /* SECURE, RANDOM, HWCAP2, EXECFN */
        0, 0
    };
#ifdef NATIVE_DESKTOP
    if (compat) {
        /* All strings and ELF addresses lie below 4 GiB. Narrow each
           element, including both words of every auxv pair. */
        sp = (sp - (1 + count + COUNT(auxv)) * sizeof(uint32_t)) & ~15UL;
        uint32_t *out = (uint32_t *)sp;
        *out++ = argc;
        for (unsigned i = 0; i < count; ++i) *out++ = pointers[i];
        for (unsigned i = 0; i < COUNT(auxv); ++i) *out++ = auxv[i];
        return sp;
    }
#endif
    sp = (sp - sizeof(uintptr_t) - count * sizeof(uintptr_t) - sizeof(auxv)) & ~15UL;
    uintptr_t *out = (uintptr_t *)sp;
    *out++ = argc;
    memcpy(out, pointers, count * sizeof(uintptr_t));
    memcpy(out + count, auxv, sizeof(auxv));
    return sp;
}

/* Validate both images completely before discarding the caller's address
   space. Archive entries may start at arbitrary byte offsets. */
static bool inspect_elf(struct elf *out, const uint8_t *image, size_t size,
                        bool interpreter) {
    const struct elf_header *h = (const void *)image;
    if (size < sizeof(*h) || memcmp(h->ident, "\177ELF\002\001\001", 7) ||
        h->machine != EM_X86_64 || h->version != 1 || h->ehsize != sizeof(*h) ||
        (h->type != ET_EXEC && h->type != ET_DYN) ||
        (interpreter && h->type != ET_DYN))
        return false;

    const size_t table_size = h->phnum * sizeof(struct program_header);
    if (!h->phnum || h->phnum > 128 || h->phentsize != sizeof(struct program_header) ||
        h->phoff > size || (h->phoff & 7) || table_size > size - h->phoff)
        return false;
    const struct program_header *p = (const void *)(image + h->phoff);
    const char *interp = NULL;
    for (unsigned i = 0; i < h->phnum; ++i) {
        if (p[i].type != PT_INTERP) continue;
        size_t n = p[i].filesz;
        if (interpreter || interp || n < 2 || n > 512 || p[i].offset > size ||
            n > size - p[i].offset)
            return false;
        interp = (const char *)image + p[i].offset;
        if (*interp != '/' || interp[n - 1] || strlen(interp) != n - 1)
            return false;
    }

    /* Accept fixed lld ET_EXEC images at 2 MiB while retaining the PIE base. */
    uintptr_t low = interpreter ? INTERP_LOW : (h->type == ET_DYN ? 4 * MIB : USER_LOW);
    uintptr_t limit = interp ? INTERP_LOW : IMAGE_END;
    uintptr_t bias = h->type == ET_DYN ? low : 0;
    uintptr_t phdr = 0;
    bool entry_valid = false;
    for (unsigned i = 0; i < h->phnum; ++i) {
        const struct program_header *s = &p[i];
        if (s->type != PT_LOAD) continue;
        if (s->filesz > s->memsz || s->offset > size ||
            s->filesz > size - s->offset || s->vaddr < low - bias ||
            s->vaddr >= limit - bias || s->memsz > limit - bias - s->vaddr)
            return false;
        if (s->align > 1 && ((s->align & (s->align - 1)) ||
            ((s->vaddr + bias - s->offset) & (s->align - 1))))
            return false;
        for (unsigned j = 0; j < i; ++j) {
            if (p[j].type == PT_LOAD && s->memsz && p[j].memsz &&
                p[j].vaddr < s->vaddr + s->memsz && s->vaddr < p[j].vaddr + p[j].memsz)
                return false;
        }
        if (h->phoff >= s->offset && h->phoff + table_size <= s->offset + s->filesz)
            phdr = bias + s->vaddr + h->phoff - s->offset;
        if ((s->flags & PF_X) && h->entry >= s->vaddr && h->entry - s->vaddr < s->filesz)
            entry_valid = true;
    }
    if (!entry_valid || !phdr) return false;
    *out = (struct elf){ image, p, h->phnum, bias, phdr, h->entry + bias, interp };
    return true;
}

/* ELF flags X/W/R become Linux PROT_READ/WRITE/EXEC. Adjacent segments
   sharing a page need the union of their permissions on that page. */
static void copy_segments(const struct elf *elf, uint8_t modes[]) {
    for (unsigned i = 0; i < elf->count; ++i) {
        const struct program_header *s = &elf->segments[i];
        if (s->type != PT_LOAD || !s->memsz) continue;
        uintptr_t addr = elf->bias + s->vaddr;
        memcpy((void *)addr, elf->image + s->offset, s->filesz);
        unsigned flags = s->flags;
        uint8_t prot = ((flags & PF_R) >> 2) | (flags & PF_W) | ((flags & PF_X) << 2);
        size_t end = (addr + s->memsz - USER_LOW + PAGE - 1) / PAGE;
        for (size_t j = (addr - USER_LOW) / PAGE; j < end; ++j)
            modes[j] |= MAPPED | prot;
    }
}

static void protect_segments(const uint8_t modes[], size_t pages, bool deny_gaps) {
    for (size_t i = 0; i < pages;) {
        size_t first = i;
        uint8_t mode = modes[i++];
        while (i < pages && modes[i] == mode) ++i;
        if (!deny_gaps && !(mode & MAPPED)) continue;
        if (runtime_call(10, USER_LOW + first * PAGE, (i - first) * PAGE,
                         mode & 7, 0, 0, 0) < 0) {
            /* runtime_init preallocates this range. The previous address
               space is already gone, so never return to stale user code. */
            console_write("ELF: image protection failed\n");
            machine_halt();
        }
    }
}

#ifdef NATIVE_DESKTOP
struct __attribute__((packed)) header32 {
    uint8_t ident[16];
    uint16_t type, machine;
    uint32_t version, entry, phoff, shoff, flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};
struct __attribute__((packed)) segment32 {
    uint32_t type, offset, vaddr, paddr, filesz, memsz, flags, align;
};
_Static_assert(sizeof(struct header32) == 52 && sizeof(struct segment32) == 32,
               "i386 ELF headers");

#define I386_LINKER "/lib/ld-linux.so.2"

/* Dynamic metadata must actually be present at its specified address in a
   file-backed load segment. Offsets here have already been range-checked. */
static bool backed32(const struct program_header segments[], unsigned count,
                     const struct program_header *s)
{
    for (unsigned i = 0; i < count; ++i) {
        const struct program_header *p = &segments[i];
        if (p->type == PT_LOAD && s->offset >= p->offset &&
            s->offset + s->filesz <= p->offset + p->filesz &&
            s->vaddr == p->vaddr + (s->offset - p->offset)) return true;
    }
    return false;
}

/* Widen all offsets and addresses before doing arithmetic. The interpreter
   must itself be an i386 ET_DYN without a second interpreter. */
static bool inspect32(struct elf *out, const uint8_t *image, size_t size,
                      struct program_header converted[128], bool interpreter)
{
    enum { EM_386 = 3, PT_DYNAMIC = 2, PT_PHDR = 6, PT_TLS = 7,
           PT_GNU_STACK = 0x6474e551 };
    const struct header32 *h = (const void *)image;
    if (size < sizeof *h || memcmp(h->ident, "\177ELF\001\001\001", 7) ||
        (h->ident[7] != 0 && h->ident[7] != 3) ||
        h->machine != EM_386 || h->version != 1 || h->flags ||
        (h->type != ET_EXEC && h->type != ET_DYN) ||
        (interpreter && h->type != ET_DYN) ||
        h->ehsize != sizeof *h || h->phentsize != sizeof(struct segment32) ||
        !h->phnum || h->phnum > 128 || h->phoff < sizeof *h || h->phoff % 4 ||
        h->phoff > size || h->phnum * sizeof(struct segment32) > size - h->phoff)
        return false;

    const struct segment32 *p = (const void *)(image + h->phoff);
    uintptr_t end = h->phoff + h->phnum * sizeof *p;
    const struct program_header *interp = NULL, *dynamic = NULL, *tls = NULL;
    for (unsigned i = 0; i < h->phnum; ++i) {
        const struct segment32 *in = &p[i];
        struct program_header *s = &converted[i];
        *s = (struct program_header){in->type, in->flags, in->offset, in->vaddr,
                                    in->paddr, in->filesz, in->memsz, in->align};
        if (s->type == PT_GNU_STACK && (s->flags & PF_X)) return false;
        if (s->type != PT_LOAD && s->type != PT_INTERP && s->type != PT_DYNAMIC &&
            s->type != PT_TLS && s->type != PT_PHDR) continue;
        if (s->offset > size || s->filesz > size - s->offset || s->filesz > s->memsz)
            return false;
        if (s->align > 1 && ((s->align & (s->align - 1)) ||
            ((s->vaddr ^ s->offset) & (s->align - 1)))) return false;
        if (s->type == PT_INTERP) {
            if (interpreter || interp || s->filesz != sizeof I386_LINKER ||
                memcmp(image + s->offset, I386_LINKER, sizeof I386_LINKER)) return false;
            interp = s;
        } else if (s->type == PT_DYNAMIC) {
            if (dynamic || !s->filesz || s->filesz % 8 || s->filesz > 32768) return false;
            dynamic = s;
        } else if (s->type == PT_TLS) {
            if (tls || s->memsz > ELF32_LD_LOW - ELF32_MAP_LOW) return false;
            tls = s;
        }
    }

    if (interpreter || interp) {
        if (!dynamic || !backed32(converted, h->phnum, dynamic) ||
            (interp && !backed32(converted, h->phnum, interp)) ||
            (tls && tls->filesz && !backed32(converted, h->phnum, tls))) return false;
        /* Require an in-bounds DT_NULL terminator. The actual relocations
           and library search are entirely the job of ld.so in ring 3. */
        uintptr_t off = 0;
        for (; off < dynamic->filesz; off += 8) {
            uint32_t tag;
            memcpy(&tag, image + dynamic->offset + off, sizeof tag);
            if (!tag) break;
        }
        if (off == dynamic->filesz) return false;
    } else if (h->type != ET_EXEC || dynamic || tls) return false;

    uintptr_t low = interpreter ? ELF32_LD_LOW : interp ? ELF32_APP_LOW : USER_LOW;
    uintptr_t limit = interpreter ? ELF32_LD_END : interp ? ELF32_APP_END : ELF32_STACK_BOTTOM;
    uintptr_t bias = h->type == ET_DYN ? low : 0;
    uintptr_t phdr = 0;
    bool entry_valid = false;
    for (unsigned i = 0; i < h->phnum; ++i) {
        const struct program_header *s = &converted[i];
        if (s->type != PT_LOAD) continue;
        if (s->vaddr < low - bias || s->vaddr >= limit - bias ||
            s->memsz > limit - bias - s->vaddr ||
            !(s->flags & PF_R) || (s->flags & ~7u) ||
            ((s->flags & PF_W) && (s->flags & PF_X)) ||
            ((s->vaddr ^ s->offset) & (PAGE - 1))) return false;
        if (s->align > 1 && (bias & (s->align - 1))) return false;
        if (!s->memsz) continue;
        /* Require disjoint pages so permissions never combine into W+X. */
        for (unsigned j = 0; j < i; ++j) {
            const struct program_header *q = &converted[j];
            if (q->type == PT_LOAD && q->memsz &&
                q->vaddr / PAGE <= (s->vaddr + s->memsz - 1) / PAGE &&
                s->vaddr / PAGE <= (q->vaddr + q->memsz - 1) / PAGE)
                return false;
        }
        if (s->offset <= h->phoff && end <= s->offset + s->filesz)
            phdr = bias + s->vaddr + h->phoff - s->offset;
        if ((s->flags & PF_X) && h->entry >= s->vaddr && h->entry - s->vaddr < s->filesz)
            entry_valid = true;
    }
    if (!phdr || !entry_valid) return false;
    for (unsigned i = 0; i < h->phnum; ++i)
        if (converted[i].type == PT_PHDR &&
            (converted[i].vaddr + bias != phdr || converted[i].offset != h->phoff ||
             converted[i].filesz != end - h->phoff)) return false;
    *out = (struct elf){ image, converted, h->phnum, bias, phdr, h->entry + bias,
                         interp ? I386_LINKER : NULL };
    return true;
}
#endif

static int launch(const char *path, const uint8_t *image, size_t size, int shm_id,
                  unsigned argc, const char *const argv[], const char *const env[]) {
    struct elf program, linker = {0};
    bool compat = false;
#ifndef NATIVE_DESKTOP
    (void)shm_id;
#else
    struct program_header converted[128], ld32[128];
    int interp_id = -1;
    bool direct_loader = false;
    compat = size >= 5 && !memcmp(image, "\177ELF\001", 5);
#ifdef NATIVE_DIAGNOSTICS
    /* Only the diagnostic image can invoke the packaged i386 linker as
       the main executable. Allow dependency listing with an absolute
       target and a clean environment, never a normal application launch. */
    if (compat && !strcmp(path, I386_LINKER)) {
        if (argc != 3 || strcmp(argv[1], "--list") || argv[2][0] != '/')
            return -ENOEXEC;
        static const char *const audit_env[] = {
            "LC_ALL=C", "LD_LIBRARY_PATH=/lib32:/usr/lib32", NULL
        };
        env = audit_env;
        direct_loader = true;
    }
#endif
    if (compat && !inspect32(&program, image, size, converted, direct_loader))
        return -ENOEXEC;
#endif
    if (!compat && !inspect_elf(&program, image, size, false)) return -ENOEXEC;
#ifdef NATIVE_DESKTOP
    /* Only a verified Home snapshot may use the amd64 interpreter.
       A sealed descriptor alone still grants i386 execution only. */
    if (shm_id >= 0 && (!program.interp ||
        (!compat && (!vfs_installed32(path) ||
                     strcmp(program.interp, "/lib64/ld-linux-x86-64.so.2")))))
        return -ENOEXEC;
#endif
    const char *adjusted[MAX_POINTERS + 1];
    if (program.interp) {
        unsigned long bytes;
        const char *interpreter = program.interp;
        const char *app = !strncmp(path, "/usr/bin/", 9) ? path + 9 :
                          !strncmp(path, "/bin/", 5) ? path + 5 : NULL;
        char marker[128] = "/usr/lib/usherb-arch/app-";
        if (!compat && app && strlen(app) < sizeof marker - strlen(marker)) {
            strcpy(marker + strlen(marker), app);
            if (pkg_lookup(marker, NULL)) {
                interpreter = "/usr/lib/usherb-arch/ld-linux-x86-64.so.2";
                unsigned n = 0;
                adjusted[n++] = "LD_LIBRARY_PATH=/usr/lib/usherb-arch:/lib/x86_64-linux-gnu";
                for (unsigned i = 0; env[i]; ++i) {
                    if (!strncmp(env[i], "LD_LIBRARY_PATH=", 16)) continue;
                    if (n >= MAX_POINTERS) return -E2BIG;
                    adjusted[n++] = env[i];
                }
                adjusted[n] = NULL;
                env = adjusted;
            }
        }
        const uint8_t *ld = NULL;
#ifdef NATIVE_DESKTOP
        if (process_mntns()) {
            int error = vfs_interp_snapshot(interpreter, compat ? 1 : 2, &interp_id, &ld, &bytes);
            if (error) return error;
        }
        if (interp_id < 0)
#endif
            ld = pkg_lookup(interpreter, &bytes);
        if (!ld) return -ENOENT;
#ifdef NATIVE_DESKTOP
        if (compat && !inspect32(&linker, ld, bytes, ld32, true)) return -ENOEXEC;
#endif
        if (!compat && !inspect_elf(&linker, ld, bytes, true)) return -ENOEXEC;
    }

    if (argc > MAX_POINTERS - 2) return -E2BIG;
    size_t total = strlen(path) + 1;
    for (unsigned i = 0; i < argc; ++i) total += strlen(argv[i]) + 1;
    unsigned envc = 0;
    while (env[envc]) {
        if (argc + envc + 2 >= MAX_POINTERS) return -E2BIG;
        total += strlen(env[envc++]) + 1;
    }
    if (total > ARG_BYTES) return -E2BIG;

#ifdef NATIVE_DESKTOP
    /* Count file-backed pages conservatively before discarding the old
       image. Anonymous BSS pages are populated on first access. */
    size_t need = ARG_BYTES + 4 * PAGE;
    const struct elf *objects[] = {&program, &linker};
    for (unsigned i = 0; i < COUNT(objects); ++i) {
        const struct elf *obj = objects[i];
        for (unsigned j = 0; j < obj->count; ++j) {
            const struct program_header *p = &obj->segments[j];
            if (p->type == PT_LOAD && p->filesz)
                need += p->filesz + 2 * PAGE;
        }
    }
    if (!runtime_exec_room(need)) return -12;
    /* Argument, header and room checks above never allocate SHM. Pin
       this second slot before resetting any mappings in the old VM.
       launch_snapshot already holds the program's own independent slot. */
    if (interp_id >= 0) vfs_shm_ref(interp_id);
    if (compat) runtime_init32();
    else
#endif
        runtime_init();
#if defined(NATIVE_DESKTOP) && defined(NATIVE_DIAGNOSTICS)
    if (!compat && !strcmp(path, "/usr/lib/firefox/firefox-bin")) {
        extern void runtime_moz_image(uintptr_t, const uint8_t *, uintptr_t);
        runtime_moz_image(program.bias, image, size);
    }
#endif
    vfs_exec();
    runtime_clear_user();
#ifdef NATIVE_DESKTOP
    uint8_t modes[(ELF32_STACK_BOTTOM - USER_LOW) / PAGE];
#else
    uint8_t modes[IMAGE_PAGES];
#endif
    size_t pages = compat ? COUNT(modes) : IMAGE_PAGES;
    memset(modes, 0, pages);
    copy_segments(&program, modes);
#ifdef NATIVE_DESKTOP
    if (shm_id >= 0) vfs_shm_put(shm_id);
#endif
    if (program.interp) copy_segments(&linker, modes);
#ifdef NATIVE_DESKTOP
    if (interp_id >= 0) vfs_shm_put(interp_id);
#endif
    protect_segments(modes, pages, compat);
    uintptr_t sp = initial_stack(path, &program, linker.bias, argc, argv, envc, env, compat);
#ifdef NATIVE_DESKTOP
    if (compat) {
        /* Direct --list reserves the normal ET_EXEC interval for ld.so's
           MAP_FIXED requests, so place its own break above that interval. */
        uintptr_t heap = direct_loader ? ELF32_APP_END : 0;
        if (program.interp) {
            for (unsigned i = 0; i < program.count; ++i) {
                const struct program_header *p = &program.segments[i];
                if (p->type == PT_LOAD && p->memsz) {
                    uintptr_t end = program.bias + p->vaddr + p->memsz;
                    if (end > heap) heap = end;
                }
            }
            heap = (heap + PAGE - 1) & ~(uintptr_t)(PAGE - 1);
        }
        runtime_finish32(heap, direct_loader);
        enter_user32(program.interp ? linker.entry : program.entry, sp);
    }
#endif
    enter_user(program.interp ? linker.entry : program.entry, sp);
}

#if defined(USHERB_INSTALLER) && defined(NATIVE_DESKTOP)
/* The first module contains two disjoint regions. Only the leading ext2
 * volume can be changed by enrollment. The static ELF has no interpreter,
 * no default accounts and no path into the normal boot archive. */
int start_enrollment(void)
{
    static const char *const args[] = { "/usr/bin/usherb-login", NULL };
    static const char *const env[] = { "LC_ALL=C", "TERM=dumb", NULL };
    if (bash_bytes <= 4*MIB || bash_bytes > 4*MIB + INSTALL_ELF_LIMIT) return -ENOEXEC;
    process_init();
    if (vfs_init() < 0) return -ENOENT;
    return launch(args[0], (const uint8_t *)INSTALL_ELF_BASE, bash_bytes - 4*MIB,
                  -1, 1, args, env);
}
#endif

int launch_bash(unsigned argc, const char *const argv[], const char *const env[]) {
    if (!bash_bytes) {
        console_write("Bash ELF: expected a Bash module <= 8 MiB and an optional "
                      "archive <= 128 MiB\n");
        return -1;
    }
    launch("/bin/bash", (const uint8_t *)USER_END, bash_bytes, -1, argc, argv, env);
    console_write("Bash ELF: could not start /bin/bash\n");
    return -1;
}

#ifdef NATIVE_DESKTOP
static int launch_snapshot(const char *path, const uint8_t *image, unsigned long bytes,
                           int id, unsigned argc, const char *const argv[], const char *const env[])
{
    vfs_shm_ref(id);
    int rc = launch(path, image, bytes, id, argc, argv, env);
    vfs_shm_put(id); /* only on validation failure */
    return rc;
}

int launch_memfd(int fd, unsigned argc, const char *const argv[], const char *const env[])
{
    unsigned long bytes;
    const uint8_t *image;
    int id = vfs_exec_memfd(fd, &image, &bytes);
    if (id < 0) return id;
    /* AT_EXECFN for execveat(fd, "", ..., AT_EMPTY_PATH). */
    char path[24] = "/dev/fd/";
    char digits[10];
    unsigned n = 0, value = (unsigned)fd;
    do { digits[n++] = '0' + value % 10; value /= 10; } while (value);
    char *p = path + 8;
    while (n) *p++ = digits[--n];
    *p = 0;
    return launch_snapshot(path, image, bytes, id, argc, argv, env);
}
#endif

int launch_program(const char *path, unsigned argc, const char *const argv[],
                   const char *const env[]) {
    unsigned long bytes;
#ifdef NATIVE_DESKTOP
    if (vfs_installed32(path)) {
        const uint8_t *copy;
        int id = vfs_snapshot32(path, &copy, &bytes);
        if (id < 0) return id;
        return launch_snapshot(path, copy, bytes, id, argc, argv, env);
    }
#endif
    const uint8_t *image = pkg_lookup(path, &bytes);
    if (!image) return -ENOENT;
    return launch(path, image, bytes, -1, argc, argv, env);
}

static void hex(uintptr_t value) {
    console_write("0x");
    for (int shift = 60; shift >= 0; shift -= 4)
        console_putc("0123456789abcdef"[(value >> shift) & 15]);
}

_Noreturn void arch_fault(const uintptr_t *frame, uintptr_t cr2) {
    if ((frame[3] & 3) == 3) {
#ifdef NATIVE_DESKTOP
        extern int process_id(void);
        extern const char *process_path(void);
        console_write("\nUser fault vector="); hex(frame[0]);
        console_write(" pid="); hex(process_id());
#ifndef NATIVE_DIAGNOSTICS
        if (!process_domain())
#endif
        {
            console_write(" program="); console_write(process_path());
            console_write(" error="); hex(frame[1]);
            console_write(" rip="); hex(frame[2]);
            if (frame[0] == 14) {
                console_write(" cr2="); hex(cr2);
            }
        }
#ifdef NATIVE_DIAGNOSTICS
        extern void runtime_moz_fault(uintptr_t, void (*)(uintptr_t));
        runtime_moz_fault(frame[2], hex);
#endif
        console_write("\n");
#endif
        process_fault(frame[0]);
    }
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
