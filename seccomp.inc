/* SPDX-License-Identifier: GPL-2.0-only */
/* Linux seccomp filter ABI for the single-CPU desktop.
 * References: Linux v6.12 include/uapi/linux/{seccomp,filter,bpf_common}.h,
 * kernel/seccomp.c (action precedence, ancestry, length accounting).
 * These are interpreted data. No JIT, tracee-owned filter memory, backwards
 * branches, or silent acceptance of actions that we cannot enforce. */
enum {
    SC_MAX = 4096, SC_POOL = 65536, SC_NODES = 1024, SC_PATH = 32768,
    SC_THREAD = 0, SC_TRAP = 0x30000, SC_ERRNO = 0x50000, SC_ALLOW = 0x7fff0000,
    SC_TSYNC = 1, SC_ESRCH = 16, SC_REACHED = 0x10000
};
#define SC_PROCESS UINT32_C(0x80000000)
#define SC_ACTION UINT32_C(0xffff0000)
struct sc_insn { uint16_t code; uint8_t yes, no; uint32_t k; };
_Static_assert(sizeof(struct sc_insn) == 8, "classic BPF instruction size");
struct sc_chain {
    unsigned base;
    uint16_t length, parent, depth, cost;
};
static struct sc_insn sc_code[SC_POOL];
static struct sc_chain sc_nodes[SC_NODES + 1];  /* zero is unfiltered */
static uint16_t sc_head[SLOTS], sc_remap[SC_NODES + 1];
static unsigned sc_top, sc_used;
static uint32_t sc_init[SC_MAX];

static int sc_supported(uint32_t action, int compat)
{
    return action == SC_ALLOW || action == SC_ERRNO || (!compat && action == SC_TRAP) ||
           action == SC_THREAD || action == SC_PROCESS;
}

/* Jumps are strictly forward. At each join keep only the scratch words
 * definitely initialized on every reachable incoming edge. */
static void sc_edge(unsigned dest, uint32_t mask)
{
    if (!mask) return;
    if (!sc_init[dest]) sc_init[dest] = mask;
    else sc_init[dest] &= mask;
}

static int sc_valid(const struct sc_insn *ins, unsigned len, int compat)
{
    if (!len || len > SC_MAX || ins[len - 1].code != 6) return 0;
    memset(sc_init, 0, len * sizeof *sc_init);
    sc_init[0] = SC_REACHED;
    for (unsigned pc = 0; pc < len; ++pc) {
        const struct sc_insn i = ins[pc];
        uint32_t mask = sc_init[pc];
        unsigned next = pc + 1;
        switch (i.code) {
        case 0x20: /* LD W ABS */
            if (i.k >= 64 || (i.k & 3)) return 0;
            break;
        case 0: case 1: case 0x80: case 0x81: /* LD/X IMM, LEN */
        case 7: case 0x87: /* TAX, TXA */
            break;
        case 2: case 3: /* ST, STX */
            if (i.k >= 16) return 0;
            if (mask) mask |= 1U << i.k;
            break;
        case 0x60: case 0x61: /* LD/X MEM */
            if (i.k >= 16 || (mask && !(mask & (1U << i.k)))) return 0;
            break;
        case 0x04: case 0x0c: case 0x14: case 0x1c: /* add/sub */
        case 0x24: case 0x2c: case 0x3c: /* multiply, divide X */
        case 0x44: case 0x4c: case 0x54: case 0x5c: /* or/and */
        case 0x6c: case 0x7c: case 0x84: /* shifts X, negate */
        case 0xa4: case 0xac: /* xor */
            break;
        case 0x34:
            if (!i.k) return 0;
            break;
        case 0x64: case 0x74:
            if (i.k >= 32) return 0;
            break;
        case 5: /* JA */
            if (i.k >= len - next) return 0;
            sc_edge(next + i.k, mask);
            continue;
        case 0x15: case 0x1d: case 0x25: case 0x2d:
        case 0x35: case 0x3d: case 0x45: case 0x4d:
            if (i.yes >= len - next || i.no >= len - next) return 0;
            sc_edge(next + i.yes, mask);
            sc_edge(next + i.no, mask);
            continue;
        case 6: /* RET K */
            if (!sc_supported(i.k & SC_ACTION, compat)) return 0;
            continue;
        default: return 0;
        }
        sc_edge(next, mask); /* last instruction is RET K */
    }
    return 1;
}

static uint32_t sc_eval(const struct sc_chain *node, const uint32_t data[16])
{
    uint32_t a = 0, x = 0, m[16] = {0};
    const struct sc_insn *ins = sc_code + node->base;
    for (unsigned pc = 0; pc < node->length;) {
        const struct sc_insn i = ins[pc++];
        uint32_t b = (i.code & 8) ? x : i.k;
        switch (i.code) {
        case 0x20: a = data[i.k >> 2]; break;
        case 0: a = i.k; break;
        case 1: x = i.k; break;
        case 0x80: a = 64; break;
        case 0x81: x = 64; break;
        case 7: x = a; break;
        case 0x87: a = x; break;
        case 2: m[i.k] = a; break;
        case 3: m[i.k] = x; break;
        case 0x60: a = m[i.k]; break;
        case 0x61: x = m[i.k]; break;
        case 0x04: case 0x0c: a += b; break;
        case 0x14: case 0x1c: a -= b; break;
        case 0x24: case 0x2c: a *= b; break;
        case 0x34: case 0x3c: if (!b) return SC_THREAD; a /= b; break;
        case 0x44: case 0x4c: a |= b; break;
        case 0x54: case 0x5c: a &= b; break;
        case 0x64: case 0x6c: a <<= b & 31; break;
        case 0x74: case 0x7c: a >>= b & 31; break;
        case 0x84: a = 0U - a; break;
        case 0xa4: case 0xac: a ^= b; break;
        case 5: pc += i.k; break;
        case 0x15: case 0x1d: pc += a == b ? i.yes : i.no; break;
        case 0x25: case 0x2d: pc += a > b ? i.yes : i.no; break;
        case 0x35: case 0x3d: pc += a >= b ? i.yes : i.no; break;
        case 0x45: case 0x4d: pc += (a & b) ? i.yes : i.no; break;
        case 6: return i.k;
        default: return SC_PROCESS;
        }
    }
    return SC_PROCESS;
}

/* Only install/clone change the per-thread heads. Kernel entry cannot be
 * preempted by another guest task. Copy live nodes in ascending allocation
 * order so old parents are always remapped before their children. */
static void sc_collect(void)
{
    memset(sc_remap, 0, sizeof sc_remap);
    for (unsigned s = 0; s < task_end; ++s) {
        if (!live(s)) continue;
        for (unsigned id = sc_head[s]; id && !sc_remap[id]; id = sc_nodes[id].parent)
            sc_remap[id] = 1;
    }
    unsigned top = 0, used = 0;
    for (unsigned id = 1; id <= sc_top; ++id) {
        if (!sc_remap[id]) continue;
        struct sc_chain n = sc_nodes[id];
        memmove(sc_code + used, sc_code + n.base, n.length * sizeof *sc_code);
        n.parent = sc_remap[n.parent];
        n.base = used;
        used += n.length;
        sc_remap[id] = ++top;
        sc_nodes[top] = n;
    }
    for (unsigned s = 0; s < task_end; ++s)
        sc_head[s] = live(s) ? sc_remap[sc_head[s]] : 0;
    sc_top = top;
    sc_used = used;
}

void process_filter_status(unsigned slot, unsigned *nnp, unsigned *depth)
{
    *nnp = protection[slot].no_new_privs;
    *depth = sc_nodes[sc_head[slot]].depth;
}

static long sc_install(unsigned flags, word addr, int compat)
{
    if (flags && flags != SC_TSYNC && flags != (SC_TSYNC | SC_ESRCH)) return -22;
    if (!user_ok(addr, compat ? 8 : 16)) return -14;
    uint16_t len;
    word code = 0;
    memcpy(&len, (const void *)addr, sizeof len);
    memcpy(&code, (const void *)(addr + (compat ? 4 : 8)), compat ? 4 : 8);
    if (!len || len > SC_MAX) return -22;
    if (!protection[active].no_new_privs) return -13;
    if (!user_ok(code, len * sizeof *sc_code)) return -14;
    if (sc_top == SC_NODES || len > SC_POOL - sc_used) sc_collect();
    if (sc_top == SC_NODES || len > SC_POOL - sc_used) return -12;
    unsigned parent = sc_head[active];
    unsigned cost = len + sc_nodes[parent].cost + (parent ? 4 : 0);
    if (cost > SC_PATH) return -12;
    memcpy(sc_code + sc_used, (const void *)code, len * sizeof *sc_code);
    if (!sc_valid(sc_code + sc_used, len, compat)) return -22;
    if (flags & SC_TSYNC) {
        for (unsigned s = 0; s < task_end; ++s) {
            if (!live(s) || tasks[s].leader != current.leader) continue;
            unsigned h = parent;
            while (h && h != sc_head[s]) h = sc_nodes[h].parent;
            if (h != sc_head[s]) {
                int tid = pid_view(pid_ns[active], s);
                return (flags & SC_ESRCH) || tid <= 0 ? -3 : tid;
            }
        }
    }
    sc_nodes[++sc_top] = (struct sc_chain){
        sc_used, len, parent, sc_nodes[parent].depth + 1, cost
    };
    sc_used += len;
    sc_head[active] = sc_top;
    if (flags & SC_TSYNC)
        for (unsigned s = 0; s < task_end; ++s)
            if (live(s) && tasks[s].leader == current.leader) {
                protection[s].no_new_privs = 1;
                sc_head[s] = sc_top;
            }
    return 0;
}

static long sc_call(unsigned op, unsigned flags, word addr, int compat)
{
    if (op == 1) return sc_install(flags, addr, compat);
    if (op == 2 && !flags) {
        uint32_t action;
        if (!user_ok(addr, sizeof action)) return -14;
        memcpy(&action, (const void *)addr, sizeof action);
        return sc_supported(action, compat) ? 0 : -95;
    }
    return -22;
}

/* Linux struct seccomp_data in x86 little-endian word order. The i386
 * arguments come from EBX..EBP and have zero upper halves. */
static uint32_t sc_result(const struct regs *r)
{
    uint32_t data[16] = { (uint32_t)r->rax, 0xc000003eU,
                          (uint32_t)r->rip, (uint32_t)(r->rip >> 32) };
    if (r->cs == USER32_CS) {
        data[1] = 0x40000003U;
        data[4] = r->rbx; data[6] = r->rcx; data[8] = r->rdx;
        data[10] = r->rsi; data[12] = r->rdi; data[14] = r->rbp;
    } else {
        const word args[6] = {r->rdi, r->rsi, r->rdx, r->r10, r->r8, r->r9};
        memcpy(data + 4, args, sizeof args);
    }
    uint32_t best = SC_ALLOW;
    for (unsigned h = sc_head[active]; h; h = sc_nodes[h].parent) {
        uint32_t v = sc_eval(&sc_nodes[h], data);
        /* Signed action order. Newer data wins on ties. */
        if ((int32_t)(v & SC_ACTION) < (int32_t)(best & SC_ACTION)) best = v;
        if ((best & SC_ACTION) == SC_PROCESS) break;
    }
    return best;
}
