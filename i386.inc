/* SPDX-License-Identifier: GPL-2.0-only */
/* Included by process.c, for compatibility mode int $0x80 only. A 32-bit
 * pointer is zero-extended, a signed fd or offset is interpreted separately.
 * Never dispatch an unrecognized number through the amd64 table. */
extern long runtime_futex32(unsigned nr, word a, word b, word c, word d, word e, word f);
extern long runtime_clock32(unsigned nr, word a, word b, word c);
extern long runtime_sigaction32(word sig, word action, word old, word size);
extern long runtime_robust32(unsigned nr, word a, word b, word c);
extern long vfs_compat_lock(int fd, unsigned cmd, word arg);
extern long vfs_compat_utimes(unsigned nr, word a, word b, word c, word d);
extern long vfs_compat_statfs(unsigned nr, word a, word b, word c);
extern long vfs_legacy_stat(unsigned nr, word arg, word dst);
extern long vfs_compat_stat(int at, word addr, word dst, unsigned flags);
extern long vfs_compat_vec(int fd, word addr, unsigned count, int writing);
extern long vfs_compat_msg(int fd, word addr, unsigned flags, int writing);
extern long vfs_compat_sendmmsg(int fd, word addr, unsigned count, unsigned flags);

static long file_result32(int fd, long result)
{
    if (result == BLOCKED) current.wait_file = vfs_fd_token(fd);
    return result;
}

/* sockaddr_un, socklen_t, int[2] and ucred use identical layouts. VFS
 * checks the actual buffers on every attempt. Never route a compat
 * msghdr, iovec or cmsghdr through the amd64 message decoder. */
static long socket32(unsigned nr, const uint32_t arg[6])
{
    int fd = (int32_t)arg[0];
    word b = arg[1], c = arg[2], d = arg[3], e = arg[4], f = arg[5];
    if (nr == 46 || nr == 47) return vfs_compat_msg(fd, b, c, nr == 46);
    if (nr == 307) return vfs_compat_sendmmsg(fd, b, c, d);

    /* Both VFS socket backends accept only fixed-width sockopts. */
    if (nr == 54 && (int32_t)e < 0) return -22;
    word len = 0;
    if (nr == 51 || nr == 52 || ((nr == 43 || nr == 288) && b)) len = c;
    if (nr == 45 && e) len = f;
    if (nr == 55) len = e;
    if (len) {
        int32_t size;
        if (!user_writable(len, sizeof size)) return -14;
        memcpy(&size, (const void *)len, sizeof size);
        if (size < 0) return -22;
    }
    if (nr == 44 && e && (int32_t)f < 0) return -22;
    return vfs_call(nr, fd, b, c, d, e, f);
}

static long socketcall32(unsigned call, word vector)
{
    /* Linux i386 socketcall number -> VFS number and exact u32 count.
       send and recv use sendto and recvfrom with a null address. */
    static const struct { uint16_t nr; uint8_t words; } ops[] = {
        [1] = {41, 3}, [2] = {49, 3}, [3] = {42, 3}, [4] = {50, 2},
        [5] = {43, 3}, [6] = {51, 3}, [7] = {52, 3}, [8] = {53, 4},
        [9] = {44, 4}, [10] = {45, 4}, [11] = {44, 6}, [12] = {45, 6},
        [13] = {48, 2}, [14] = {54, 5}, [15] = {55, 5},
        [16] = {46, 3}, [17] = {47, 3}, [18] = {288, 4}, [20] = {307, 4}
    };
    if (call == 19) return -38; /* recvmmsg */
    if (!call || call >= sizeof ops / sizeof ops[0]) return -22;

    /* For syscall 102 EBX holds the operation, not the fd expected by
       ready(). Pin the arguments and check the open description here.
       A newly allocated task always enters in RUN, never with an old retry. */
    struct request32 { uint32_t args[6]; word token; };
    static struct request32 pending[SLOTS];
    struct request32 *p = &pending[active];
    if (current.state == RETRY) {
        if (!p->token || vfs_fd_token((int32_t)p->args[0]) != p->token) return -9;
    } else {
        word bytes = ops[call].words * sizeof(uint32_t);
        if (!user_ok(vector, bytes)) return -14;
        *p = (struct request32){0};
        memcpy(p->args, (const void *)vector, bytes);
    }
    long result = socket32(ops[call].nr, p->args);
    p->token = result == BLOCKED ? vfs_fd_token((int32_t)p->args[0]) : 0;
    return result;
}

static long clone32(struct regs *r, word flags, word stack, word parent_tid,
                    word tls, word child_tid)
{
    /* i386 passes a pointer to a descriptor, not an FS base. Install it
     * only in the new thread, inheriting the caller's selector number. */
    if (flags & (CLONE_NEWUSER | CLONE_NEWNS | CLONE_NEWPID | CLONE_NEWNET))
        return clone_userns(r, flags, stack, parent_tid, child_tid);
    if (flags & 0x10000) {
        struct user_desc32 desc = {0};
        unsigned slot = free_slot();
        if (slot == SLOTS) return -11;
        if (flags & 0x80000) {
            if (!user_ok(tls, sizeof desc)) return -14;
            memcpy(&desc, (const void *)tls, sizeof desc);
            if (desc.entry - TLS32_FIRST >= TLS32_COUNT) return -22;
            int rc = desc32_valid(&desc);
            if (rc) return rc;
        }
        /* No preemption or allocation between free_slot and clone_thread. */
        long id = clone_thread(r, flags & ~0x80000UL, stack, parent_tid, child_tid, 0);
        if (id > 0 && (flags & 0x80000))
            compat[slot].tls[desc.entry - TLS32_FIRST] = desc;
        return id;
    }
    if (flags == (0x100 | 0x4000 | 17))
        return fork_child(r, 0, 0, 1, stack);
    const word set = 0x01000000, clear = 0x00200000;
    if ((flags & ~(set | clear)) != 17 || stack) return -22;
    if ((flags & (set | clear)) && !user_writable(child_tid, sizeof(int))) return -14;
    return fork_child(r, (flags & set) ? child_tid : 0, (flags & clear) ? child_tid : 0, 0, 0);
}

/* time64 on i386 has a 32-bit tv_nsec and four bytes of padding. */
static long timeout64_32(word addr, word *ms)
{
    if (!addr) { *ms = FOREVER; return 0; }
    struct { int64_t seconds; int32_t nsec, padding; } ts;
    if (!user_ok(addr, sizeof ts)) return -14;
    memcpy(&ts, (const void *)addr, sizeof ts);
    if (ts.seconds < 0 || (uint32_t)ts.nsec >= 1000000000u) return -22;
    if ((word)ts.seconds > (~0UL - 1000) / 1000) return -75;
    *ms = (word)ts.seconds * 1000 + ((word)ts.nsec + 999999) / 1000000;
    return 0;
}

static long timeout32(word addr, word *ms)
{
    if (!addr) { *ms = FOREVER; return 0; }
    int32_t ts[2];
    if (!user_ok(addr, sizeof ts)) return -14;
    memcpy(ts, (const void *)addr, sizeof ts);
    if (ts[0] < 0 || (uint32_t)ts[1] >= 1000000000u) return -22;
    *ms = (word)ts[0] * 1000 + ((word)ts[1] + 999999) / 1000000;
    return 0;
}

/* IPC multiplexer uses a 32-bit pointer to union semun, unlike direct
 * semctl which passes the union in a register. sembuf is six bytes on
 * both ABIs. Timeouts are relative and never restart on a retry. */
static long sem_wait32(word id, word ops, word count, word timeout, int wide)
{
    if (timeout && !current.timed) {
        word ms;
        long rc = wide ? timeout64_32(timeout, &ms) : timeout32(timeout, &ms);
        if (rc) return rc;
        timer(ms);
    }
    long rc = vfs_call(65, id, ops, count, 0, 0, 0);
    if (rc != BLOCKED || !expired(&current)) return rc;
    vfs_release_send(active);
    return -11;
}

static long ipc32(word call, word id, word second, word third, word ptr, word fifth)
{
    switch (call & 0xffffu) {
    case 1: return sem_wait32(id, ptr, second, 0, 0); /* SEMOP */
    case 2: return vfs_call(64, id, second, third, 0, 0, 0); /* SEMGET */
    case 3: { /* SEMCTL */
        /* Do not write a modern semid64_ds over the smaller legacy ABI. */
        if (third == 2) return -22;
        uint32_t arg;
        if (!user_ok(ptr, sizeof arg)) return -14;
        memcpy(&arg, (const void *)ptr, sizeof arg);
        return vfs_call(66, id, second, third, arg, 0, 0);
    }
    case 4: return sem_wait32(id, ptr, second, fifth, 0);
    case 21: { /* IPC SHMAT returns the address via the third argument */
        if ((call >> 16) != 0) return -22;
        if (!user_writable(third, sizeof(uint32_t))) return -14;
        long address = vfs_call(30, id, ptr, second, 0, 0, 0);
        if (address < 0) return address;
        uint32_t result = address;
        memcpy((void *)third, &result, sizeof result);
        return 0;
    }
    case 22: return runtime_call(67, ptr, 0, 0, 0, 0, 0);
    case 23: return vfs_call(29, id, second, third, 0, 0, 0);
    case 24:
        if (second == 2) return -22; /* old shmid_ds */
        return vfs_call(31, id, second, ptr, 0, 0, 0);
    default: return -38;
    }
}

static long invoke32(struct regs *r)
{
    unsigned nr = (uint32_t)r->rax;
    word a = (uint32_t)r->rbx, b = (uint32_t)r->rcx, c = (uint32_t)r->rdx;
    word d = (uint32_t)r->rsi, e = (uint32_t)r->rdi, f = (uint32_t)r->rbp;
    const word max_io = 0x7ffff000u;
    switch (nr) {
    case 30: case 271: case 299: case 320: case 412:
        return vfs_compat_utimes(nr, a, b, c, d);
    case 1: exit_thread((a & 255) << 8); return 0;
    case 252: finish((a & 255) << 8); return 0;
    case 2: case 190: return fork_child(r, 0, 0, nr == 190, 0);
    case 120: return clone32(r, a, b, c, d, e);
    case 310: return unshare_userns(a);
    case 7: case 114:
        if (nr == 114 && d) return -38; /* i386 rusage has 32-bit timeval */
        return wait_child((int)a, b, (unsigned)c, 0);
    case 11: {
        if (exec_busy()) return -16;
        struct regs args = *r;
        args.rdi = a; args.rsi = b; args.rdx = c;
        long rc = exec_tool(&args);
        if (!rc) *r = args; /* built-in 64-bit applet */
        return rc;
    }
    case 20: return process_local_pid(process_id());
    case 64: return process_parent_id();
    case 224: return process_local_pid(process_tid());
    case 37: return kill_local((int)a, b);
    case 238: return thread_signal(0, (int)a, b);
    case 270: return (int)a > 0 ? thread_signal((int)a, (int)b, c) : -22;
    case 57: return runtime_call(109, a, b, 0, 0, 0, 0);
    case 65: return process_local_pid(runtime_pgid());
    case 66: return runtime_call(112, 0, 0, 0, 0, 0, 0);
    case 132: case 147: return runtime_call(nr == 132 ? 121 : 124, a, 0, 0, 0, 0, 0);
    case 24: case 47: case 49: case 50: case 138: case 139: {
        unsigned id = process_map_id(process_uid(), nr == 47 || nr == 50 || nr == 139);
        return id > UINT16_MAX ? OVERFLOW_ID : id;
    }
    case 199: case 200: case 201: case 202: case 215: case 216:
        return process_map_id(process_uid(), !(nr & 1));
    case 80: case 205: return runtime_call(115, a, b, 0, 0, 0, 0);
    case 81: case 206: return runtime_call(116, a, b, 0, 0, 0, 0);
    case 165: case 171: { /* old i386 getresuid/getresgid use 16-bit ids */
        unsigned mapped = process_map_id(process_uid(), nr == 171);
        uint16_t id = mapped > UINT16_MAX ? OVERFLOW_ID : mapped;
        if (!user_writable(a, 2) || !user_writable(b, 2) || !user_writable(c, 2)) return -14;
        memcpy((void *)a, &id, 2);
        memcpy((void *)b, &id, 2);
        memcpy((void *)c, &id, 2);
        return 0;
    }
    case 209: case 211: return runtime_call(nr == 209 ? 118 : 120, a, b, c, 0, 0, 0);
    case 23: case 46: case 213: case 214:
        return runtime_call(nr == 23 || nr == 213 ? 105 : 106, a, 0, 0, 0, 0, 0);
    case 70: case 71: case 203: case 204:
        return runtime_call(nr == 70 || nr == 203 ? 113 : 114, a, b, 0, 0, 0, 0);
    case 164: case 170: case 208: case 210:
        return runtime_call(nr == 164 || nr == 208 ? 117 : 119, a, b, c, 0, 0, 0);
    case 88: return process_uid() ? -1 : -38; /* no i386 reboot implementation */
    case 60: return runtime_call(95, a, 0, 0, 0, 0, 0);
    case 122: return runtime_call(63, a, 0, 0, 0, 0, 0);
    case 158: return 0; /* int80_dispatch yields below */
    case 168: return poll_read(a, b, (int)c < 0 ? FOREVER : c);
    case 309: case 414: { /* ppoll, ppoll_time64 */
        if (current.timed) return poll_read(a, b, current.timeout);
        word ms;
        long rc = nr == 414 ? timeout64_32(c, &ms) : timeout32(c, &ms);
        if (rc) return rc;
        rc = runtime_wait_mask(d, e, 0);
        return rc ? rc : poll_read(a, b, ms);
    }
    case 116: return runtime_sysinfo32(a);
    case 96: case 97: return priority_call(nr == 97, a, b, c);
    case 117: return ipc32(a, b, c, d, e, f);
    case 393: return vfs_call(64, a, b, c, 0, 0, 0);
    case 394: return vfs_call(66, a, b, c, d, 0, 0);
    case 395: return vfs_call(29, a, b, c, 0, 0, 0);
    case 396: return vfs_call(31, a, b, c, 0, 0, 0);
    case 397: return vfs_call(30, a, b, c, 0, 0, 0);
    case 398: return runtime_call(67, a, 0, 0, 0, 0, 0);
    case 420: return sem_wait32(a, b, c, d, 1);
    case 254: return vfs_call(213, a, 0, 0, 0, 0, 0);
    case 255: return vfs_call(233, a, b, c, d, 0, 0);
    case 256: case 319: case 441: {
        /* epoll_event is 12 bytes on both ABIs. The scheduler retries
           with the original epoll open description and deadline. */
        if (nr != 256) {
            long rc = runtime_wait_mask(e, f, 0);
            if (rc) return rc;
        }
        word timeout = current.timed ? current.timeout : ((int32_t)d < 0 ? FOREVER : d);
        if (nr == 441 && !current.timed) {
            long rc = timeout64_32(d, &timeout);
            if (rc) return rc;
        }
        return file_result32(a, poll_result(vfs_epoll((int)a, b, (int)c), timeout));
    }
    /* Fixed-width Linux inotify records are identical on i386 and x86-64. */
    case 291: return vfs_call(253, 0, 0, 0, 0, 0, 0);
    case 292: return vfs_call(254, a, b, c, 0, 0, 0);
    case 293: return vfs_call(255, a, b, 0, 0, 0, 0);
    case 332: return vfs_call(294, a, 0, 0, 0, 0, 0);
    case 321: return vfs_call(282, a, b, c, 0, 0, 0); /* signalfd */
    case 327: return vfs_call(289, a, b, c, d, 0, 0); /* signalfd4 */
    case 323: return vfs_call(284, a, 0, 0, 0, 0, 0);
    case 328: return vfs_call(290, a, b, 0, 0, 0, 0);
    case 329: return vfs_call(291, a, 0, 0, 0, 0, 0);
    case 184: case 185: return cap_sets(nr == 185, a, b);
    case 172: /* prctl */
        return desktop_prctl(a, b, c, d, e);
    case 174: return runtime_sigaction32(a, b, c, d);
    /* Both ABIs use eight kernel signal-mask bytes, little endian. */
    case 175: return runtime_call(14, a, b, c, d, 0, 0); /* rt_sigprocmask */
    case 176: return runtime_call(127, a, b, 0, 0, 0, 0);
    case 240: case 422:
        return runtime_futex32(nr, a, b, c, d, e, f);
    case 243: case 244: return thread_area32(a, nr == 243);
    case 258: return runtime_call(218, a, 0, 0, 0, 0, 0);
    case 311: case 312: return runtime_robust32(nr, a, b, c);
    case 318: return runtime_call(309, a, b, 0, 0, 0, 0);
    case 76: case 191: return runtime_getrlimit32(a, b, nr == 76);
    case 340: return runtime_call(302, a, b, c, d, 0, 0); /* prlimit64 */
    case 354: return sc_call(a, b, c, 1);
    case 355: return runtime_call(318, a, b, c, 0, 0, 0);
    case 13: case 78: case 162: /* time, gettimeofday, nanosleep */
    case 265: case 266: case 267: /* time32 clock_gettime/getres/nanosleep */
    case 407: /* clock_nanosleep_time64 has padding after tv_nsec */
        return runtime_clock32(nr, a, b, c);
    case 403: case 406: /* time64 output layout matches amd64 */
        return runtime_call(nr == 403 ? 228 : 229, a, b, 0, 0, 0, 0);

    case 45: return runtime_call(12, a, 0, 0, 0, 0, 0);
    case 91: return runtime_call(11, a, b, 0, 0, 0, 0);
    case 125: return runtime_call(10, a, b, c, 0, 0, 0);
    case 163: return runtime_call(25, a, b, c, d, e, 0);
    case 192: return runtime_call(9, a, b, c, d, (int)e, f << 12); /* mmap2 */
    case 218: return runtime_call(27, a, b, c, 0, 0, 0); /* mincore */
    case 219: return runtime_call(28, a, b, c, 0, 0, 0);

    case 102: return socketcall32(a, b);
    case 345: return file_result32((int)a, vfs_compat_sendmmsg((int)a, b, c, d));
    case 359: case 360: case 361: case 362: case 363:
    case 364: case 365: case 366: case 367: case 368:
    case 369: case 370: case 371: case 372: case 373: {
        static const uint16_t direct[] = {
            41, 53, 49, 42, 50,     /* socket, socketpair, bind, connect, listen */
            288, 55, 54, 51, 52,   /* accept4, get/set option, local/peer name */
            44, 46, 45, 47, 48     /* sendto, sendmsg, recvfrom, recvmsg, shutdown */
        };
        const uint32_t args[6] = {a, b, c, d, e, f};
        return file_result32((int32_t)a, socket32(direct[nr - 359], args));
    }
    case 3: case 4:
        return file_result32(a, vfs_call(nr == 4, a, b, c > max_io ? max_io : c, 0, 0, 0));
    case 145: case 146:
        return file_result32(a, vfs_compat_vec(a, b, c, nr == 146));
    case 180: case 181:
        return file_result32(a, vfs_call(nr == 180 ? 17 : 18, a, b,
                             c > max_io ? max_io : c, (e << 32) | d, 0, 0));
    case 5: return vfs_call(2, a, b, c, 0, 0, 0);
    case 6: return vfs_call(3, a, 0, 0, 0, 0, 0);
    case 8: return vfs_call(85, a, b, 0, 0, 0, 0);
    case 9: return vfs_call(86, a, b, 0, 0, 0, 0);
    case 303: return vfs_call(265, a, b, c, d, e, 0);
    case 10: return vfs_call(87, a, 0, 0, 0, 0, 0);
    case 12: return vfs_call(80, a, 0, 0, 0, 0, 0);
    case 61: return vfs_call(161, a, 0, 0, 0, 0, 0);
    case 14: return vfs_call(133, a, b, c, 0, 0, 0);
    case 15: return vfs_call(90, a, b, 0, 0, 0, 0);
    case 94: return vfs_call(91, a, b, 0, 0, 0, 0);
    case 306: return vfs_call(268, a, b, c, 0, 0, 0);
    case 19: {
        long pos = vfs_call(8, a, (int)b, c, 0, 0, 0);
        return pos > INT32_MAX ? -75 : pos;
    }
    case 442: return vfs_call(442, a, b, c, d, e, 0);
    case 21: return vfs_call(165, a, b, c, d, e, 0);
    case 52: return vfs_call(166, a, b, 0, 0, 0, 0);
    case 217: return vfs_call(155, a, b, 0, 0, 0, 0);
    case 33: return vfs_call(21, a, b, 0, 0, 0, 0);
    case 38: return vfs_call(82, a, b, 0, 0, 0, 0);
    case 39: return vfs_call(83, a, b, 0, 0, 0, 0);
    case 40: return vfs_call(84, a, 0, 0, 0, 0, 0);
    case 41: return vfs_call(32, a, 0, 0, 0, 0, 0);
    case 42: return vfs_call(22, a, 0, 0, 0, 0, 0);
    case 54: /* Only identical wire layouts; fb_fix_screeninfo is different. */
        if (b != 0x5401 && b != 0x540f && b != 0x5413 && b != 0x541b &&
            b != 0x5421 && b != 0x5429 && b != 0xb703 && b != 0x802c542a) return -25;
        return vfs_call(16, a, b, c, 0, 0, 0);
    /* Linux v6.12 arch/x86/kernel/sys_ia32.c. Both ABIs have a
       split offset, only fadvise64_64 also splits the length. */
    case 250: return vfs_call(221, a, (c << 32) | b, d, e, 0, 0);
    case 272: return vfs_call(221, a, (c << 32) | b, (e << 32) | d, f, 0, 0);
    case 324: return vfs_call(285, a, b, (d << 32) | c, (f << 32) | e, 0, 0);
    case 55: case 221:
        if ((b >= 5 && b <= 7) || (b >= 12 && b <= 14)) {
            if (nr == 55 && b >= 12) return -22;
            return file_result32((int)a, vfs_compat_lock((int)a, b, c));
        }
        if (b > 4 && (b < 1030 || b > 1034)) return -38;
        return vfs_call(72, a, b, c, 0, 0, 0);
    case 63: return vfs_call(33, a, b, 0, 0, 0, 0);
    case 83: return vfs_call(88, a, b, 0, 0, 0, 0);
    case 85: return vfs_call(89, a, b, c, 0, 0, 0);
    case 93: return vfs_call(77, a, (int)b, 0, 0, 0, 0);
    case 99: case 100: case 268: case 269: return vfs_compat_statfs(nr, a, b, c);
    case 106: case 107: case 108: return vfs_legacy_stat(nr, a, b);
    case 118: case 148: return vfs_call(nr == 118 ? 74 : 75, a, 0, 0, 0, 0, 0);
    case 133: return vfs_call(81, a, 0, 0, 0, 0, 0);
    case 140: { /* _llseek(fd, high, low, result, whence) */
        if (!user_writable(d, sizeof(word))) return -14;
        long pos = vfs_call(8, a, (b << 32) | c, e, 0, 0, 0);
        if (pos < 0) return pos;
        memcpy((void *)d, &pos, sizeof pos);
        return 0;
    }
    case 144: return runtime_call(26, a, b, c, 0, 0, 0);
    case 143: return file_result32(a, vfs_call(73, a, b, 0, 0, 0, 0));
    case 183: return vfs_call(79, a, b, 0, 0, 0, 0);
    case 193: return vfs_call(76, a, (c << 32) | b, 0, 0, 0, 0);
    case 194: return vfs_call(77, a, (c << 32) | b, 0, 0, 0, 0);
    case 195: case 196: return vfs_compat_stat(-100, a, b, nr == 196 ? 0x100 : 0);
    case 197: return (int)a < 0 ? -9 : vfs_compat_stat(a, 0, b, 0x1000);
    case 220: return vfs_call(217, a, b, c, 0, 0, 0);
    case 295: return vfs_call(257, a, b, c, d, 0, 0);
    case 296: return vfs_call(258, a, b, c, 0, 0, 0);
    case 297: return vfs_call(259, a, b, c, d, 0, 0);
    case 300: return vfs_compat_stat((int)a, b, c, d);
    case 301: return vfs_call(263, a, b, c, 0, 0, 0);
    case 302: return vfs_call(264, a, b, c, d, 0, 0);
    case 304: return vfs_call(266, a, b, c, 0, 0, 0);
    case 305: return vfs_call(267, a, b, c, d, 0, 0);
    case 307: return vfs_call(269, a, b, c, 0, 0, 0);
    case 330: return vfs_call(292, a, b, c, 0, 0, 0);
    case 331: return vfs_call(293, a, b, 0, 0, 0, 0);
    case 353: return vfs_call(316, a, b, c, d, e, 0);
    case 356: return vfs_call(319, a, b, 0, 0, 0, 0);
    case 383: return vfs_call(332, a, b, c, d, e, 0); /* statx */
    case 439: return vfs_call(439, a, b, c, d, 0, 0);
    default: return -38;
    }
}
