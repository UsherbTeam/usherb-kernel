/* SPDX-License-Identifier: GPL-2.0-only */
/* Included by proc.inc in Native. Only the boot CPU is online. */
#include "rtl8139.h"

struct cpu_regs { uint32_t a, b, c, d; };
_Static_assert(sizeof(struct cpu_regs) == 16, "CPUID register order");

static struct cpu_regs cpu_leaf(unsigned leaf)
{
    struct cpu_regs r;
    __asm__ volatile ("cpuid" : "=a"(r.a), "=b"(r.b), "=c"(r.c), "=d"(r.d)
                      : "0"(leaf), "2"(0));
    return r;
}

/* Linux's cpu MHz line is a guest rate, not a physical host clock. Prefer
 * nominal base MHz. Otherwise use the virtual TSC frequency, from the
 * crystal ratio, VMware's timing leaf or an actual PIT calibration. */
static unsigned cpu_khz(unsigned max, struct cpu_regs id)
{
    if (max >= 0x16) {
        unsigned mhz = cpu_leaf(0x16).a & 0xffff;
        if (mhz) return mhz * 1000;
    }
    if (!(id.d & (1u << 4))) return 0;
    if (max >= 0x15) {
        struct cpu_regs ratio = cpu_leaf(0x15);
        if (ratio.a && ratio.b && ratio.c) {
            uint64_t khz = (uint64_t)ratio.c * ratio.b / ratio.a / 1000;
            if (khz && khz <= UINT32_MAX) return khz;
        }
    }
    if (id.c & (1u << 31)) {
        struct cpu_regs hv = cpu_leaf(0x40000000);
        if (hv.a >= 0x40000010 && !memcmp((const char *)&hv + 4, "VMwareVMware", 12)) {
            unsigned khz = cpu_leaf(0x40000010).a;
            if (khz) return khz;
        }
    }
    return measured_tsc_khz();
}

/* Linux flag spellings for a subset of CPUID. The kernel saves FX state
 * only, so never advertise AVX, XSAVE or other extended state support. */
enum { BASIC_D, BASIC_C, LEAF7_B, EXT_D, EXT_C, POWER_D };
static const struct { unsigned char reg, bit; char name[14]; } cpu_flags[] = {
    {BASIC_D,0,"fpu"}, {BASIC_D,1,"vme"}, {BASIC_D,2,"de"}, {BASIC_D,3,"pse"},
    {BASIC_D,4,"tsc"}, {BASIC_D,5,"msr"}, {BASIC_D,6,"pae"}, {BASIC_D,7,"mce"},
    {BASIC_D,8,"cx8"}, {BASIC_D,9,"apic"}, {BASIC_D,12,"mtrr"}, {BASIC_D,13,"pge"},
    {BASIC_D,14,"mca"}, {BASIC_D,15,"cmov"}, {BASIC_D,16,"pat"}, {BASIC_D,17,"pse36"},
    {BASIC_D,19,"clflush"}, {BASIC_D,23,"mmx"}, {BASIC_D,24,"fxsr"},
    {BASIC_D,25,"sse"}, {BASIC_D,26,"sse2"},
    {EXT_D,11,"syscall"}, {EXT_D,20,"nx"}, {EXT_D,22,"mmxext"}, {EXT_D,26,"pdpe1gb"},
    {EXT_D,27,"rdtscp"}, {EXT_D,29,"lm"}, {POWER_D,8,"constant_tsc"},
    {BASIC_C,0,"pni"}, {BASIC_C,1,"pclmulqdq"}, {BASIC_C,9,"ssse3"},
    {BASIC_C,13,"cx16"}, {BASIC_C,19,"sse4_1"}, {BASIC_C,20,"sse4_2"},
    {BASIC_C,22,"movbe"}, {BASIC_C,23,"popcnt"}, {BASIC_C,25,"aes"},
    {BASIC_C,30,"rdrand"}, {BASIC_C,31,"hypervisor"},
    {EXT_C,0,"lahf_lm"}, {EXT_C,5,"abm"}, {EXT_C,6,"sse4a"}, {EXT_C,8,"3dnowprefetch"},
    {LEAF7_B,3,"bmi1"}, {LEAF7_B,8,"bmi2"}, {LEAF7_B,9,"erms"},
    {LEAF7_B,18,"rdseed"}, {LEAF7_B,19,"adx"}, {LEAF7_B,29,"sha_ni"}
};

static char *cpu_label(char *p, const char *data, size_t n)
{
    while (n && *data == ' ') { ++data; --n; }
    while (n && *data) {
        unsigned char c = *data++;
        *p++ = c >= 32 && c < 127 ? c : '?';
        --n;
    }
    return p;
}

static size_t cpu_record(char *out)
{
    struct cpu_regs base = cpu_leaf(0), id = cpu_leaf(1);
    uint32_t vendor[] = {base.b, base.d, base.c};
    unsigned ext = cpu_leaf(0x80000000).a;
    unsigned family = (id.a >> 8) & 15, model = (id.a >> 4) & 15;
    if (family == 6 || family == 15) model |= (id.a >> 12) & 0xf0;
    if (family == 15) family += (id.a >> 20) & 255;
    char *p = proc_text(out, "processor\t: 0\nvendor_id\t: ");
    p = cpu_label(p, (const char *)vendor, sizeof vendor);
    p = proc_number(proc_text(p, "\ncpu family\t: "), family);
    p = proc_number(proc_text(p, "\nmodel\t\t: "), model);
    if (ext >= 0x80000004) {
        struct cpu_regs brand[] = {
            cpu_leaf(0x80000002), cpu_leaf(0x80000003), cpu_leaf(0x80000004)
        };
        p = cpu_label(proc_text(p, "\nmodel name\t: "), (const char *)brand, sizeof brand);
    }
    p = proc_number(proc_text(p, "\nstepping\t: "), id.a & 15);
    unsigned khz = cpu_khz(base.a, id);
    if (khz) {
        p = proc_number(proc_text(p, "\ncpu MHz\t\t: "), khz / 1000);
        *p++ = '.';
        for (unsigned scale = 100; scale; scale /= 10)
            *p++ = '0' + khz / scale % 10;
    }
    p = proc_text(p, "\ncpu cores\t: 1\nflags\t\t:");
    struct cpu_regs x = {0};
    if (ext >= 0x80000001) x = cpu_leaf(0x80000001);
    const uint32_t bits[] = {
        [BASIC_D] = id.d, [BASIC_C] = id.c, [LEAF7_B] = base.a >= 7 ? cpu_leaf(7).b : 0,
        [EXT_D] = x.d, [EXT_C] = x.c, [POWER_D] = ext >= 0x80000007 ? cpu_leaf(0x80000007).d : 0
    };
    for (unsigned i = 0; i < COUNT(cpu_flags); ++i) {
        if (!(bits[cpu_flags[i].reg] & (1u << cpu_flags[i].bit))) continue;
        *p++ = ' ';
        p = proc_text(p, cpu_flags[i].name);
    }
    return proc_text(p, "\n\n") - out;
}

static long proc_cpuinfo(struct file *f, char *buf, size_t count)
{
    /* Serialized VFS. Fixed fields with 12 vendor bytes and 48 brand bytes
     * need under 300 bytes. Each flag's space replaces the string's NUL. */
    static char text[320 + COUNT(cpu_flags) * sizeof cpu_flags[0].name];
    static size_t length;
    if (!length) length = cpu_record(text);
    if (f->pos >= length) return 0;
    if (count > length - f->pos) count = length - f->pos;
    memcpy(buf, text + f->pos, count);
    f->pos += count;
    return count;
}
