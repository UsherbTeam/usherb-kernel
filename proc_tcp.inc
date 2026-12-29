/* SPDX-License-Identifier: GPL-2.0-only */
/* Included by proc.inc. A process inspector needs the same inode from
 * stat(), readlink() and /proc/net/tcp. Only live TCP sockets are visible
 * across processes. Never hand a peer descriptor to the opener or resolve
 * an ordinary file, directory, memfd or namespace handle on its behalf.
 * All checks run again on every lookup, directory read and TCP table read. */

static int tcp_inspectable(unsigned slot)
{
    if (current.empty_root) return 0;
    if (slot == active_slot) return 1;
    return process_uid_at(slot) == process_uid() &&
        process_net_serial_at(slot) == process_netns() &&
        process_mnt_serial_at(slot) == process_mnt_serial() &&
        process_userns(slot) == process_userns(active_slot) &&
        runtime_dumpable(slot);
}

static const struct file *tcp_descriptor(unsigned slot, unsigned fd)
{
    const struct file *f = contexts[slot].fd[fd].file;
    return f && f->kind == INET_NODE && f->inet.type == SOCK_STREAM &&
           inet_row(f->inet.id, process_netns(), NULL) ? f : NULL;
}

static int peer_socket_view(const struct proc_view *v)
{
    return !v->task && v->state != 'Z' && v->leader != active_slot &&
           tcp_inspectable(v->leader);
}

static int peer_socket_dir(const struct proc_view *v)
{
    if (!EQ(v->leaf, "/fd") || !peer_socket_view(v)) return 0;
    for (unsigned fd = 0; fd < NFD; ++fd)
        if (tcp_descriptor(v->leader, fd)) return 1;
    return 0;
}

static const struct file *peer_socket_link(const struct proc_view *v)
{
    if (strncmp(v->leaf, "/fd/", 4) || !peer_socket_view(v)) return NULL;
    const char *p = v->leaf + 4;
    if (!*p || (p[0] == '0' && p[1])) return NULL;
    unsigned fd = 0;
    for (; *p; ++p) {
        if (*p < '0' || *p > '9') return NULL;
        fd = fd * 10 + (*p - '0');
        if (fd >= NFD) return NULL;
    }
    return tcp_descriptor(v->leader, fd);
}

static int tcp_net_file(const char *p)
{
    if (EQ(p, "/proc/net/tcp")) return 1;
    struct proc_view v;
    return proc_lookup(p, &v) && !v.task && v.leader == active_slot && EQ(v.leaf, "/net/tcp");
}

static char *tcp_hex(char *p, unsigned value, int width)
{
    while (width--) *p++ = "0123456789ABCDEF"[(value >> (4 * width)) & 15];
    return p;
}

static char *tcp_literal(char *p, const char *s)
{
    while (*s) *p++ = *s++;
    return p;
}

/* Linux Documentation/networking/proc_net_tcp.rst. Keep partial reads
 * and EOF meaningful even when the caller uses a tiny stdio buffer. */
static size_t tcp_piece(const char *line, size_t n, size_t *skip, char *out, size_t left)
{
    if (*skip >= n) { *skip -= n; return 0; }
    size_t take = n - *skip;
    if (take > left) take = left;
    memcpy(out, line + *skip, take);
    *skip = 0;
    return take;
}

static long proc_tcp_read(struct file *f, char *buf, size_t count)
{
    static const char header[] =
        "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n";
    if (current.empty_root || !tcp_net_file(f->path) || proc_stale(f)) return -EACCES;
    size_t skip = f->pos;
    size_t done = tcp_piece(header, sizeof header - 1, &skip, buf, count);
    /* One row per open description even if duplicated, inherited or
       passed to another task. Stable ordering by file-table index. */
    unsigned char visible[NOPEN] = {0};
    for (unsigned slot = 0; slot < VFS_SLOTS; ++slot) {
        int ppid;
        const char *exe;
        char state;
        if (!process_query(slot, &ppid, &state, &exe) || state == 'Z' ||
            !tcp_inspectable(slot)) continue;
        for (unsigned fd = 0; fd < NFD; ++fd) {
            const struct file *s = contexts[slot].fd[fd].file;
            if (s && s->kind == INET_NODE && s->inet.type == SOCK_STREAM)
                visible[s - files] = 1;
        }
    }
    unsigned index = 0;
    for (unsigned i = 0; i < NOPEN && done < count; ++i) {
        struct inet_row row;
        if (!visible[i] || !inet_row(files[i].inet.id, process_netns(), &row)) continue;
        char line[180], *p = line;
        *p++ = ' ';
        p = proc_number(p, index++);
        p = tcp_literal(p, ": ");
        p = tcp_hex(p, row.local_ip, 8); *p++ = ':';
        p = tcp_hex(p, row.port, 4); *p++ = ' ';
        p = tcp_hex(p, row.remote_ip, 8); *p++ = ':';
        p = tcp_hex(p, row.remote, 4); *p++ = ' ';
        p = tcp_hex(p, row.state, 2); *p++ = ' ';
        p = tcp_hex(p, row.tx, 8); *p++ = ':';
        p = tcp_hex(p, row.rx, 8);
        p = tcp_literal(p, " 00:00000000 ");
        p = tcp_hex(p, row.retries, 8); *p++ = ' ';
        p = proc_number(p, process_map_id(process_uid(), 0));
        p = tcp_literal(p, " 0 ");
        p = proc_number(p, files[i].inet_ino);
        *p++ = '\n';
        done += tcp_piece(line, p - line, &skip, buf + done, count - done);
    }
    f->pos += done;
    return done;
}
