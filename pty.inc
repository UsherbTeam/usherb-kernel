/* SPDX-License-Identifier: GPL-2.0-only */
/* Included by vfs.c only for NATIVE_DESKTOP. PTY endpoints are TTY_NODEs.
 * A signed device number names the pair: +(n+1) master, -(n+1) slave.
 * The physical console has device zero. Lifetime follows open descriptions,
 * not descriptor numbers, so dup, fork and SCM_RIGHTS need no special cases. */
#define PTS_DIR "/dev/pts"
enum { PT_COUNT = 8, PT_SIZE = 32768, PT_MASK = PT_SIZE - 1, PT_NOCTTY = 0400 };
enum {
    PT_ISIG = 1, PT_CANON = 2, PT_ECHO = 8, PT_ECHOE = 16, PT_ECHOK = 32,
    PT_ECHONL = 64, PT_NOFLSH = 128, PT_ECHOCTL = 512, PT_EXTEN = 32768,
    PT_ISTRIP = 32, PT_INLCR = 64, PT_IGNCR = 128, PT_ICRNL = 256,
    PT_IXON = 1024, PT_POST = 1, PT_ONLCR = 4,
    PT_INTR = 0, PT_QUIT = 1, PT_ERASE = 2, PT_KILL = 3, PT_EOF = 4,
    PT_TIME = 5, PT_MIN = 6, PT_START = 8, PT_STOP = 9, PT_SUSP = 10,
    PT_EOL = 11, PT_LNEXT = 15, PT_EOL2 = 16
};

struct pt_termios {
    uint32_t input, output, control, local;
    unsigned char line, cc[19];
    uint32_t ispeed, ospeed;
};
_Static_assert(offsetof(struct pt_termios, ispeed) == 36 &&
               sizeof(struct pt_termios) == 44, "x86-64 TCGETS and TCGETS2");

struct pt_queue {
    unsigned head, size;
    unsigned char bytes[PT_SIZE];
};
struct pt_pair {
    int master, locked, slaves, ever_opened, sid, group, stopped, quoted;
    unsigned mode, owner; /* permissions and Linux UID of the live slave */
    struct pt_termios term;
    uint16_t winsize[4];
    struct pt_queue input, output;
    unsigned ready, eof;
    /* 0 = data, 1 = last byte of a line, 2 = EOF marker (no data byte). */
    unsigned char ends[PT_SIZE];
    unsigned long last_input;
};
struct pt_pool {
    struct pt_pair pairs[PT_COUNT];
    struct { unsigned long token, start; } timers[VFS_SLOTS];
};
_Static_assert(sizeof(struct pt_pool) <= (1UL << 20), "PTY space [309,310) MiB");
_Static_assert(PT_COUNT <= 10, "one digit devpts names");
static struct pt_pool *const pts = (void *)(309UL << 20);
extern int process_tty_signal(int sid, int group, unsigned sig);
extern unsigned long net_millis(void);

static int pt_active(int n)
{
    return pts->pairs[n].master || pts->pairs[n].slaves;
}

static int pt_child(const char *p)
{
    return !strncmp(p, PTS_DIR "/", sizeof PTS_DIR);
}

/* Access follows a live endpoint, including dup and fork. A numeric
   devpts path, the same Unix UID or an unrelated session ID is not a
   capability. Closing the last fd also drops access on slot reuse. */
static int pt_holds(int n)
{
    if ((unsigned)n >= PT_COUNT || !pt_active(n)) return 0;
    if (!process_uid()) return 1;
    if (process_domain() || process_mntns()) return 0;
    for (int i = 0; i < NFD; ++i) {
        const struct file *f = current.fd[i].file;
        if (f && f->kind == TTY_NODE && (f->device == n+1 || f->device == -n-1))
            return 1;
    }
    return 0;
}

static unsigned pt_device(const char *p)
{
    if (EQ(p, "/dev/ptmx") || EQ(p, PTS_DIR "/ptmx")) return 0x502;
    if (!pt_child(p)) return 0;
    p += sizeof PTS_DIR;
    unsigned n = (unsigned)(*p - '0');
    return n < PT_COUNT && !p[1] && pt_holds(n) ? 0x8800u + n : 0;
}

static int pt_fd(const struct file *f)
{
    return f->kind == TTY_NODE && f->device != 0;
}

static struct pt_pair *pt_get(const struct file *f)
{
    return &pts->pairs[(f->device > 0 ? f->device : -f->device) - 1];
}

static int pt_session(int sid)
{
    for (int i = 0; i < PT_COUNT; ++i) {
        struct pt_pair *p = &pts->pairs[i];
        if (p->master && p->sid && p->sid == sid) return i;
    }
    return -1;
}

/* No physical tty fallback for a graphical application. */
static int pt_access(const char *path)
{
    if (process_mntns() || process_domain()) return 0;
    if (EQ(path, "/dev/tty")) return pt_holds(pt_session(runtime_sid()));
    return !!pt_device(path);
}

static int pt_attach(struct pt_pair *p)
{
    int sid = runtime_sid();
    if (!sid || sid != process_id() || !p->master) return -EPERM;
    if (p->sid == sid) return 0;
    if (p->sid || pt_session(sid) >= 0) return -EPERM;
    p->sid = sid;
    p->group = runtime_pgid();
    return 0;
}

/* Linux also exposes the slave via TIOCGPTPEER, without a path lookup. */
static int pt_open(int master, int n, unsigned flags)
{
    if ((flags & 3) == 3 || (flags & DIRECTORY)) return -EINVAL;
    if (process_mntns() || process_domain() || (!master && !pt_holds(n))) return -EACCES;
    int fd = free_fd(0);
    if (fd < 0) return fd;
    struct file *f = free_file();
    if (!f) return -EMFILE;
    if (master) {
        for (n = 0; n < PT_COUNT && pt_active(n); ++n) {}
        if (n == PT_COUNT) return -ENOSPC;
    } else if ((unsigned)n >= PT_COUNT) return -ENOENT;
    struct pt_pair *p = &pts->pairs[n];
    char path[] = PTS_DIR "/0";
    path[sizeof path - 2] += n;
    if (master) {
        memset(p, 0, sizeof *p);
        p->master = p->locked = 1;
        p->mode = 0620;
        p->owner = process_uid();
        p->term = (struct pt_termios){
            0x500, 5, 0xbf, 0x8a3b, 0,
            {3, 28, 127, 21, 4, 0, 1, 0, 17, 19, 26, 0, 18, 15, 23, 22},
            38400, 38400
        };
        p->winsize[0] = 24;
        p->winsize[1] = 80;
    } else {
        if (!p->master || p->locked) return -EIO;
        ++p->slaves;
        p->ever_opened = 1;
        if (!(flags & PT_NOCTTY)) (void)pt_attach(p);
    }
    *f = (struct file){ .refs = 1, .flags = flags & ~(CREATE | EXCL | TRUNC | CLOEXEC),
                        .kind = TTY_NODE, .device = master ? n+1 : -n-1 };
    strcpy(f->path, master ? "/dev/ptmx" : path);
    current.fd[fd] = (struct descriptor){f, !!(flags & CLOEXEC)};
    return fd;
}

static int pt_signal(struct pt_pair *p, unsigned sig)
{
    if (!p->sid || !p->group) return 0;
    int rc = process_tty_signal(p->sid, p->group, sig);
    return rc == -ENOSYS ? -EOPNOTSUPP : rc;
}

/* Erase only the discarded suffix of a ring, including a wrapped line.
 * Ordinary reads clear each byte immediately after copying it out. */
static void pt_trim(struct pt_queue *q, unsigned char *ends, unsigned keep)
{
    unsigned n = q->size - keep;
    if (!n) return;
    unsigned start = (q->head + keep) & PT_MASK;
    unsigned first = PT_SIZE - start;
    if (first > n) first = n;
    memset(q->bytes + start, 0, first);
    if (ends) memset(ends + start, 0, first);
    if (n > first) {
        memset(q->bytes, 0, n - first);
        if (ends) memset(ends, 0, n - first);
    }
    q->size = keep;
}

static void pt_flush_input(struct pt_pair *p)
{
    pt_trim(&p->input, p->ends, 0);
    p->input.head = p->ready = p->eof = p->quoted = 0;
}

static void pt_flush_output(struct pt_pair *p)
{
    pt_trim(&p->output, NULL, 0);
    p->output.head = 0;
}

static void pt_close(const struct file *f)
{
    struct pt_pair *p = pt_get(f);
    if (f->device < 0) {
        if (!--p->slaves) {
            /* The master can still drain output written before close. */
            pt_flush_input(p);
            p->sid = p->group = 0;
        }
    } else {
        p->master = 0;
        /* Slave reads return EOF after hangup, even with queued input. */
        pt_flush_input(p);
        pt_flush_output(p);
        (void)pt_signal(p, 1); /* SIGHUP */
        p->sid = p->group = 0;
    }
}

static int pt_hung(const struct file *f, const struct pt_pair *p)
{
    return f->device > 0 ? p->ever_opened && !p->slaves : !p->master;
}

static int pt_readable(const struct file *f)
{
    struct pt_pair *p = pt_get(f);
    if (pt_hung(f, p)) return 1;
    if (f->device > 0) return p->output.size != 0;
    if (p->term.local & PT_CANON) return p->ready != 0;
    unsigned min = p->term.cc[PT_TIME] ? 1 : p->term.cc[PT_MIN];
    return p->input.size && p->input.size >= min;
}

static short pt_poll(struct file *f, short events)
{
    struct pt_pair *p = pt_get(f);
    short result = 0;
    if ((f->flags & 3) != 1 && pt_readable(f)) result |= events & (IN | RDNORM);
    if (pt_hung(f, p)) return result | HUP;
    int writable = f->device > 0 ? p->input.size < PT_SIZE :
                   !p->stopped && p->output.size + 2 <= PT_SIZE;
    if ((f->flags & 3) && writable) result |= events & (OUT | WRNORM);
    return result;
}

static void pt_put(struct pt_queue *q, unsigned char c)
{
    q->bytes[(q->head + q->size++) & PT_MASK] = c;
}

static int pt_output(struct pt_pair *p, unsigned char c)
{
    int cr = c == '\n' && (p->term.output & (PT_POST | PT_ONLCR)) == (PT_POST | PT_ONLCR);
    if (p->output.size + 1 + cr > PT_SIZE) return 0;
    if (cr) pt_put(&p->output, '\r');
    pt_put(&p->output, c);
    return 1;
}

static int pt_match(const struct pt_pair *p, unsigned cc, unsigned char c)
{
    return c && c == p->term.cc[cc];
}

static void pt_echo(struct pt_pair *p, unsigned char c)
{
    if (!(p->term.local & PT_ECHO)) return;
    if ((p->term.local & PT_ECHOCTL) && (c < 32 || c == 127) && c != '\n' && c != '\t') {
        pt_output(p, '^');
        c ^= 64;
    }
    pt_output(p, c);
}

/* Return one for a consumed byte, zero for queue pressure, or -errno. */
static int pt_input(struct pt_pair *p, unsigned char c)
{
    struct pt_queue *q = &p->input;
    unsigned in = p->term.input, mode = p->term.local;
    int canonical = mode & PT_CANON, end = 0;
    if (in & PT_ISTRIP) c &= 127;
    if (!p->quoted) {
        if (c == '\r') {
            if (in & PT_IGNCR) return 1;
            if (in & PT_ICRNL) c = '\n';
        } else if (c == '\n' && (in & PT_INLCR)) c = '\r';
        if (in & PT_IXON) {
            if (pt_match(p, PT_STOP, c)) { p->stopped = 1; return 1; }
            if (pt_match(p, PT_START, c)) { p->stopped = 0; return 1; }
        }
        if (mode & PT_ISIG) {
            int sig = pt_match(p, PT_INTR, c) ? 2 : pt_match(p, PT_QUIT, c) ? 3 :
                      pt_match(p, PT_SUSP, c) ? 20 : 0;
            if (sig) {
                TRY(pt_signal(p, sig));
                if (!(mode & PT_NOFLSH)) {
                    pt_flush_input(p);
                    pt_flush_output(p);
                }
                p->stopped = 0;
                pt_echo(p, c);
                return 1;
            }
        }
        if (canonical) {
            if ((mode & PT_EXTEN) && pt_match(p, PT_LNEXT, c)) {
                p->quoted = 1;
                return 1;
            }
            if (pt_match(p, PT_ERASE, c)) {
                if (q->size > p->ready) {
                    pt_trim(q, p->ends, q->size - 1);
                    if ((mode & PT_ECHO) && (mode & PT_ECHOE)) {
                        pt_output(p, '\b'); pt_output(p, ' '); pt_output(p, '\b');
                    } else pt_echo(p, c);
                }
                return 1;
            }
            if (pt_match(p, PT_KILL, c)) {
                pt_trim(q, p->ends, p->ready);
                pt_echo(p, c);
                if (mode & PT_ECHOK) pt_echo(p, '\n');
                return 1;
            }
            if (pt_match(p, PT_EOF, c)) end = 2;
            else if (c == '\n' || pt_match(p, PT_EOL, c) ||
                     ((mode & PT_EXTEN) && pt_match(p, PT_EOL2, c))) end = 1;
        }
    }
    if (q->size == PT_SIZE) return 0;
    p->quoted = 0;
    /* Leave room for newline even on an overlong line. */
    if (canonical && !end && q->size - p->ready >= 4095) return 1;
    p->ends[(q->head + q->size) & PT_MASK] = end;
    pt_put(q, c);
    if (!canonical || end) p->ready = q->size;
    if (end == 2) ++p->eof;
    else if (canonical && (mode & PT_ECHONL) && c == '\n') pt_output(p, c);
    else pt_echo(p, c);
    return 1;
}

/* Linux VMIN/VTIME: timeout from read() if MIN=0, otherwise from the
 * last arriving byte. The scheduler retries the saved syscall in place. */
static int pt_raw_wait(struct pt_pair *p, struct file *f, size_t count)
{
    unsigned min = p->term.cc[PT_MIN], ms = p->term.cc[PT_TIME] * 100u;
    unsigned n = p->input.size, slot = process_slot();
    if (min > count) min = count;
    if (f->flags & NONBLOCK) return !n && (min || ms);
    if (n >= min && (min || n || !ms)) goto ready;
    if (!ms || (min && !n)) return 1;
    unsigned long now = net_millis();
    if (!min && pts->timers[slot].token != f->token) {
        pts->timers[slot].token = f->token;
        pts->timers[slot].start = now;
    }
    if (now - (min ? p->last_input : pts->timers[slot].start) < ms) return 1;
ready:
    pts->timers[slot].token = 0;
    return 0;
}

static long pt_io(struct file *f, char *buf, size_t count, int writing)
{
    struct pt_pair *p = pt_get(f);
    int master = f->device > 0;
    size_t n = 0;
    if (writing) {
        if (pt_hung(f, p)) return -EIO;
        if (!master && p->stopped) return would_block(f, 0);
        while (n < count) {
            int rc = master ? pt_input(p, buf[n]) : pt_output(p, buf[n]);
            if (rc < 0 && !n) return rc;
            if (rc <= 0) break;
            ++n;
        }
        if (n && master) p->last_input = net_millis();
        return n ? (long)n : would_block(f, 0);
    }
    if (master) {
        struct pt_queue *q = &p->output;
        if (!q->size) return pt_hung(f, p) ? -EIO : would_block(f, 0);
        while (n < count && q->size) {
            buf[n++] = q->bytes[q->head];
            q->bytes[q->head] = 0;
            q->head = (q->head + 1) & PT_MASK;
            --q->size;
        }
        return n;
    }
    if (!p->master) return 0;
    if (p->term.local & PT_CANON) {
        if (!p->ready) return would_block(f, 0);
    } else {
        if (!f->token) f->token = ++next_generation;
        if (pt_raw_wait(p, f, count)) return would_block(f, 0);
    }
    struct pt_queue *q = &p->input;
    while (p->ready) {
        unsigned end = p->ends[q->head];
        if (n == count && end != 2) break;
        if (end == 2) --p->eof;
        else buf[n++] = q->bytes[q->head];
        q->bytes[q->head] = p->ends[q->head] = 0;
        q->head = (q->head + 1) & PT_MASK;
        --q->size;
        --p->ready;
        if (end) break;
    }
    return n;
}

static int pt_set_term(struct pt_pair *p, unsigned long arg, size_t size, int flush)
{
    if (!user_ok(arg, size)) return -EFAULT;
    struct pt_termios next = p->term;
    memcpy(&next, (const void *)arg, size);
    if (next.line) return -EOPNOTSUPP;
    if (flush) pt_flush_input(p);
    if ((next.local ^ p->term.local) & PT_CANON) {
        /* Do not strand bytes already queued when the line discipline changes.
         * A VEOF marker has no byte value in the raw stream. */
        struct pt_queue *q = &p->input;
        unsigned n = 0;
        for (unsigned j = 0; j < q->size; ++j) {
            unsigned k = (q->head+j) & PT_MASK;
            if (p->ends[k] != 2) q->bytes[(q->head+n++) & PT_MASK] = q->bytes[k];
            p->ends[k] = 0;
        }
        pt_trim(q, p->ends, n);
        p->ready = n;
        p->eof = p->quoted = 0;
        if (n && (next.local & PT_CANON)) p->ends[(q->head+n-1) & PT_MASK] = 1;
    }
    if (!(next.input & PT_IXON)) p->stopped = 0;
    p->term = next;
    return 0;
}

static long pt_ioctl(struct file *f, unsigned request, unsigned long arg)
{
    struct pt_pair *p = pt_get(f);
    int master = f->device > 0;
    int value;
    const void *src = &value;
    size_t size = sizeof value;
    switch (request) {
    case 0x80045430: /* TIOCGPTN */
        if (!master) return -ENOTTY;
        value = f->device - 1;
        break;
    case 0x40045431: /* TIOCSPTLCK */
        if (!master) return -ENOTTY;
        if (!user_ok(arg, sizeof value)) return -EFAULT;
        memcpy(&value, (void *)arg, sizeof value);
        p->locked = !!value;
        return 0;
    case 0x80045439: /* TIOCGPTLCK */
        if (!master) return -ENOTTY;
        value = p->locked;
        break;
    case 0x5441: /* TIOCGPTPEER */
        if (!master) return -ENOTTY;
        if (arg & ~(unsigned long)(3 | NONBLOCK | PT_NOCTTY | CLOEXEC)) return -EINVAL;
        return pt_open(0, f->device - 1, arg);
    case 0x5401: case 0x802c542a: /* TCGETS and TCGETS2 */
        src = &p->term;
        size = request == 0x5401 ? 36 : sizeof p->term;
        break;
    case 0x5402: case 0x5403: case 0x5404:
        return pt_set_term(p, arg, 36, request == 0x5404);
    case 0x402c542b: case 0x402c542c: case 0x402c542d:
        return pt_set_term(p, arg, sizeof p->term, request == 0x402c542d);
    case 0x540e: /* TIOCSCTTY */
        return master ? -ENOTTY : pt_attach(p);
    case 0x5422: /* TIOCNOTTY */
        if (master || !p->sid || p->sid != runtime_sid()) return -ENOTTY;
        if (p->sid != process_id()) return -EOPNOTSUPP;
        (void)pt_signal(p, 1);
        p->sid = p->group = 0;
        return 0;
    case 0x5429: /* TIOCGSID */
    case 0x540f: /* TIOCGPGRP */
        if (!master && (!p->sid || p->sid != runtime_sid())) return -ENOTTY;
        if (request == 0x5429 && !p->sid) return -ENOTTY;
        value = request == 0x5429 ? p->sid : p->group;
        break;
    case 0x5410: /* TIOCSPGRP */
        if (!p->sid || p->sid != runtime_sid()) return -ENOTTY;
        if (!user_ok(arg, sizeof value)) return -EFAULT;
        memcpy(&value, (void *)arg, sizeof value);
        if (value <= 0) return -EINVAL;
        if (value != runtime_pgid() &&
            (runtime_call(124, value, 0, 0, 0, 0, 0) != p->sid ||
             runtime_call(121, value, 0, 0, 0, 0, 0) != value)) return -EPERM;
        p->group = value;
        return 0;
    case 0x5413: /* TIOCGWINSZ */
        src = p->winsize;
        size = sizeof p->winsize;
        break;
    case 0x5414: /* TIOCSWINSZ */
        if (!user_ok(arg, sizeof p->winsize)) return -EFAULT;
        if (memcmp(p->winsize, (void *)arg, sizeof p->winsize)) {
            memcpy(p->winsize, (void *)arg, sizeof p->winsize);
            (void)pt_signal(p, 28); /* SIGWINCH */
        }
        return 0;
    case 0x541b: /* FIONREAD / TIOCINQ */
        value = master ? p->output.size : p->ready - p->eof;
        break;
    case 0x5411: /* TIOCOUTQ: writes are already in the peer's queue. */
    case 0x5424: /* TIOCGETD: N_TTY */
        value = 0;
        break;
    case 0x540b: /* TCFLSH */
        if (arg > 2) return -EINVAL;
        if (arg == 2 || arg == (unsigned)master) pt_flush_input(p);
        if (arg == 2 || arg != (unsigned)master) pt_flush_output(p);
        return 0;
    case 0x540a: /* TCXONC */
        if (arg > 1) return -EOPNOTSUPP;
        p->stopped = !arg;
        return 0;
    default:
        return -ENOTTY;
    }
    if (!user_writable(arg, size)) return -EFAULT;
    memcpy((void *)arg, src, size);
    return 0;
}
