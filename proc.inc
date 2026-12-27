/* SPDX-License-Identifier: GPL-2.0-only */
/* Read-only process views. The scheduler owns PID allocation and process
 * state, including zombies awaiting waitpid. Never retain a path pointer
 * supplied by process_query across a syscall boundary. */
extern int process_query(unsigned slot, int *ppid, char *state, const char **path);

struct proc_view {
    unsigned slot;
    int pid, ppid;
    char state;
    const char *path, *leaf;
};

static int proc_tree(const char *p)
{
    return EQ(p, "/proc") || !strncmp(p, "/proc/", 6);
}

static int proc_lookup(const char *p, struct proc_view *v)
{
    if (strncmp(p, "/proc/", 6)) return 0;
    p += 6;
    unsigned pid = 0;
    if (!strncmp(p, "self", 4)) {
        pid = process_id();
        p += 4;
    } else {
        if (*p < '1' || *p > '9') return 0;
        while (*p >= '0' && *p <= '9') {
            unsigned digit = *p++ - '0';
            if (pid > (0x7fffffffu - digit) / 10) return 0;
            pid = pid * 10 + digit;
        }
    }
    if (!pid || (*p && *p != '/')) return 0;
    v->leaf = p;
    for (v->slot = 0; v->slot < VFS_SLOTS; ++v->slot) {
        v->pid = process_query(v->slot, &v->ppid, &v->state, &v->path);
        if (v->pid == (int)pid) return 1;
    }
    return 0;
}

static int proc_dir(const char *p)
{
    struct proc_view v;
    return proc_lookup(p, &v) && !*v.leaf;
}

static int proc_kind(const char *p)
{
    struct proc_view v;
    if (!proc_lookup(p, &v)) return -ENOENT;
    if (!*v.leaf) return DIR_NODE;
    if (EQ(v.leaf, "/stat") || EQ(v.leaf, "/status")) return PROC_NODE;
    if (EQ(v.leaf, "/exe")) return LINK_NODE;
    return -ENOENT;
}

/* Every use of a process slot has a distinct generation. An fd to an
 * earlier process must not start following a recycled PID. */
static uint64_t proc_tag(const char *p)
{
    struct proc_view v;
    if (strncmp(p, "/proc/", 6) || p[6] == 's') return 0;
    return proc_lookup(p, &v) ? generation[v.slot] : 0;
}

static int proc_stale(const struct file *f)
{
    return f->proc_tag && f->proc_tag != proc_tag(f->path);
}

static char *proc_number(char *out, unsigned n)
{
    char digits[10];
    unsigned used = 0;
    do { digits[used++] = '0' + n % 10; n /= 10; } while (n);
    while (used) *out++ = digits[--used];
    *out = 0;
    return out;
}

static void proc_open_name(struct file *f, const char *path)
{
    /* Resolve self when opening the file, including across dup and fork. */
    if (f->kind == PROC_NODE && !strncmp(path, "/proc/self/", 11)) {
        strcpy(f->path, "/proc/");
        char *end = proc_number(f->path + 6, process_id());
        strcpy(end, path + 10);
    } else strcpy(f->path, path);
    f->proc_tag = proc_tag(f->path);
}

/* Directory cookies are tied to slots. A disappearing task must not
 * shift another PID behind the cursor of a short getdents64 read. */
static unsigned proc_cookie;
static void proc_list(void (*emit)(const char *, int))
{
    emit("self", 1);
    for (unsigned slot = 0; slot < VFS_SLOTS; ++slot) {
        struct proc_view v;
        int pid = process_query(slot, &v.ppid, &v.state, &v.path);
        if (!pid) continue;
        char name[11];
        proc_number(name, pid);
        proc_cookie = 3 + slot; /* ., .., self */
        emit(name, 1);
    }
    proc_cookie = 0;
}

static char *proc_text(char *dst, const char *s)
{
    while (*s) *dst++ = *s++;
    return dst;
}

static const char *state_name(char state)
{
    switch (state) {
    case 'R': return "running";
    case 'S': return "sleeping";
    case 'T': return "stopped";
    case 'Z': return "zombie";
    default: return "unknown";
    }
}

static long proc_read(struct file *f, char *buf, size_t count)
{
    struct proc_view v;
    if (!proc_lookup(f->path, &v) || generation[v.slot] != f->proc_tag) return -ENOENT;
    /* Linux TASK_COMM_LEN includes the terminating NUL. Keep the one-line
     * format intact even if a program name contains a control character. */
    const char *name = v.path ? v.path : "";
    for (const char *p = name; *p; ++p) if (*p == '/') name = p + 1;
    char comm[16];
    size_t i = 0;
    while (i < sizeof comm - 1 && name[i]) {
        unsigned char c = name[i];
        comm[i++] = c < 32 || c == 127 ? '?' : c;
    }
    comm[i] = 0;

    /* The longest record is under 200 bytes even with 10-digit PIDs. */
    char text[256], *p = text;
    if (EQ(v.leaf, "/stat")) {
        long group = 0, session = 0;
        if (v.state != 'Z') {
            group = runtime_call(121, v.pid, 0, 0, 0, 0, 0);
            session = runtime_call(124, v.pid, 0, 0, 0, 0, 0);
        }
        p = proc_number(p, v.pid);
        p = proc_text(p, " (");
        p = proc_text(p, comm);
        p = proc_text(p, ") ");
        *p++ = v.state; *p++ = ' ';
        p = proc_number(p, v.ppid); *p++ = ' ';
        p = proc_number(p, group > 0 ? group : 0); *p++ = ' ';
        p = proc_number(p, session > 0 ? session : 0);
        /* Fields 7..24 end at RSS. One thread, no accounting yet. */
        for (unsigned field = 7; field <= 24; ++field) {
            *p++ = ' ';
            *p++ = field == 20 ? '1' : '0';
        }
        *p++ = '\n';
    } else {
        p = proc_text(p, "Name:\t");
        p = proc_text(p, comm);
        p = proc_text(p, "\nState:\t");
        *p++ = v.state;
        p = proc_text(p, " (");
        p = proc_text(p, state_name(v.state));
        p = proc_text(p, ")\nTgid:\t");
        p = proc_number(p, v.pid);
        p = proc_text(p, "\nPid:\t");
        p = proc_number(p, v.pid);
        p = proc_text(p, "\nPPid:\t");
        p = proc_number(p, v.ppid);
        p = proc_text(p, "\nUid:\t0\t0\t0\t0\nGid:\t0\t0\t0\t0\nThreads:\t1\n");
    }
    size_t n = p - text;
    if (f->pos >= n) return 0;
    if (count > n - f->pos) count = n - f->pos;
    memcpy(buf, text + f->pos, count);
    f->pos += count;
    return count;
}
