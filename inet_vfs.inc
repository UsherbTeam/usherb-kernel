/* SPDX-License-Identifier: GPL-2.0-only */
/* IPv4 sockets on the Linux syscall ABI. No fd is exported outside the
 * guest. The address and port in sockaddr_in use network byte order. */
struct ip_address {
    uint16_t family;
    unsigned char port[2], ip[4], pad[8];
};
_Static_assert(sizeof(struct ip_address) == 16, "Linux sockaddr_in");

static char *ip_decimal(char *out, unsigned n)
{
    if (n >= 100) *out++ = '0' + n / 100;
    if (n >= 10) *out++ = '0' + (n / 10) % 10;
    *out++ = '0' + n % 10;
    return out;
}

/* Return the DNS server leased to this VM, including nonstandard VMnet8
 * subnets. No fallback to a fixed public resolver, including when offline. */
static const unsigned char *resolver_text(size_t *size)
{
    static char buf[96];
    unsigned char ip[4];
    char *end = buf;
    if (!process_netns() && !inet_dns_server(ip)) {
        strcpy(buf, "nameserver ");
        end += 11;
        for (int i = 0; i < 4; ++i) {
            if (i) *end++ = '.';
            end = ip_decimal(end, ip[i]);
        }
        strcpy(end, "\noptions timeout:2 attempts:2 single-request\n");
    } else strcpy(buf, "# Interface offline\n");
    *size = strlen(buf);
    return (const unsigned char *)buf;
}

static int ip_install(int fd, struct file *f, int id, unsigned type, unsigned flags)
{
    *f = (struct file){ .kind = INET_NODE, .refs = 1, .flags = 2 | (flags & NONBLOCK),
                        .inet = {id, type} };
    /* A fresh inode on reuse, disjoint from AF_UNIX's three-digit IDs.
       The low byte identifies a live IPv4 slot even across a wrap. */
    static unsigned epoch;
    f->inet_ino = 0x10000000u | ((++epoch & 0x000fffff) << 8) | (unsigned)id;
    strcpy(f->path, "socket:[");
    strcpy(proc_number(f->path + 8, f->inet_ino), "]");
    current.fd[fd] = (struct descriptor){f, !!(flags & CLOEXEC)};
    return fd;
}

static int ip_open(unsigned type, int protocol)
{
    unsigned kind = type & ~(CLOEXEC | NONBLOCK);
    if (kind != SOCK_STREAM && kind != SOCK_DGRAM) return -EOPNOTSUPP;
    if (protocol && protocol != (kind == SOCK_STREAM ? 6 : 17)) return -EPROTONOSUPPORT;
    int fd = free_fd(0);
    struct file *f = free_file();
    if (fd < 0 || !f) return -EMFILE;
    int id = inet_open_profile(kind, process_netns(), process_domain());
    if (id < 0) return id;
    return ip_install(fd, f, id, kind, type);
}

static short ip_poll(struct file *f, short events)
{
    int mask = inet_events(f->inet.id);
    if (mask < 0) return ERR;
    if (mask & IN) mask |= RDNORM;
    if (mask & OUT) mask |= WRNORM;
    return mask & (events | ERR | HUP);
}

static int ip_in(unsigned long addr, unsigned len, struct ip_address *a)
{
    if (len < sizeof *a) return -EINVAL;
    if (!user_ok(addr, sizeof *a)) return -EFAULT;
    memcpy(a, (const void *)addr, sizeof *a);
    if (a->family != 2) return -EAFNOSUPPORT;
    return 0;
}

static unsigned ip_port(const struct ip_address *a)
{
    return a->port[0] * 256u + a->port[1];
}

static int ip_output_size(unsigned long addr, unsigned long len, unsigned *n)
{
    if (!user_writable(len, sizeof *n)) return -EFAULT;
    memcpy(n, (void *)len, sizeof *n);
    if ((int)*n < 0) return -EINVAL;
    if (*n > sizeof(struct ip_address)) *n = sizeof(struct ip_address);
    return *n && !user_writable(addr, *n) ? -EFAULT : 0;
}

/* Timer state belongs to the blocked thread, even if several threads
   wait on the same socket. Nonblocking calls never arm a deadline. */
static int ip_retry(struct file *f, int writing, unsigned flags, int error)
{
    if (would_block(f, flags) != VFS_RETRY) return error;
    long ms = inet_timeout_ms(f->inet.id, writing, -1);
    if (ms < 0) return (int)ms;
    return task_socket_expired(ms) ? error : VFS_RETRY;
}

/* Vectors are already checked by the VFS; keep the contiguous path free of
 * extra copies. UDP preserves record boundaries even with many iovecs. */
static long ip_vectors(struct file *f, const struct vector *v, size_t count,
                       size_t bytes, int writing, unsigned flags, struct message *m)
{
    const int udp = f->inet.type == SOCK_DGRAM;
    const unsigned allowed = MSG_DONTWAIT | MSG_NOSIGNAL |
        (writing ? MSG_MORE | 0x800u /* MSG_CONFIRM */ : MSG_PEEK | MSG_TRUNC | MSG_CMSG_CLOEXEC);
    if (flags & ~allowed) return -EOPNOTSUPP;
    if (!bytes && !udp) return 0;
    struct ip_address address = { .family = 2 };
    const unsigned char *ip = NULL;
    if (writing && m) {
        if (m->controllen) return -EOPNOTSUPP;
        if (m->name && m->namelen) {
            if (!udp) return -EISCONN;
            TRY(ip_in(m->name, m->namelen, &address));
            ip = address.ip;
        }
    }
    if (bytes > sizeof ipc->ip_scratch) {
        if (writing && udp) return -EMSGSIZE;
        bytes = sizeof ipc->ip_scratch;
    }
    unsigned char *data = count == 1 && bytes ? (void *)v->base : ipc->ip_scratch;
    if (writing && count > 1) {
        size_t used = 0;
        for (size_t i = 0; i < count && used < bytes; ++i) {
            size_t n = v[i].len < bytes - used ? v[i].len : bytes - used;
            if (n) memcpy(data + used, (const void *)v[i].base, n);
            used += n;
        }
    }
    unsigned port = 0;
    inet_pump();
    int rc = writing ? inet_send(f->inet.id, data, bytes, ip, ip_port(&address)) :
                       inet_recv(f->inet.id, data, bytes, address.ip, &port,
                                 (flags & (MSG_PEEK | MSG_TRUNC)) | (udp ? MSG_TRUNC : 0));
    ep_after_io(f, rc, writing);
    if (rc == -EAGAIN) return ip_retry(f, writing, flags, rc);
    if (rc < 0 || writing) return rc;
    size_t take = bytes < (unsigned)rc ? bytes : (unsigned)rc;
    if (count > 1 && (udp || !(flags & MSG_TRUNC))) {
        size_t used = 0;
        for (size_t i = 0; i < count && used < take; ++i) {
            size_t n = v[i].len < take - used ? v[i].len : take - used;
            if (n) memcpy((void *)v[i].base, data + used, n);
            used += n;
        }
    }
    if (m) {
        m->controllen = 0;
        if (take < (unsigned)rc) m->flags |= MSG_TRUNC;
        unsigned n = m->namelen;
        m->namelen = 0;
        if (m->name && udp) {
            address.port[0] = port >> 8;
            address.port[1] = port;
            if (n > sizeof address) n = sizeof address;
            if (n) memcpy((void *)m->name, &address, n);
            m->namelen = sizeof address;
        }
    }
    return flags & MSG_TRUNC ? (long)rc : (long)take;
}

/* The UDP ICMP path keeps the original destination and offender.
 * Linux sock_extended_err is 16 bytes on both ABIs. The control header
 * differs, so pack it using the same ABI as the requesting process. */
static long ip_receive_error(struct file *f, struct message_io *io)
{
    struct inet_report r;
    inet_pump();
    TRY(inet_report(f->inet.id, &r));
    struct message *m = &io->hdr;
    struct ip_address dst = { .family = 2, .port = { r.port >> 8, r.port } };
    memcpy(dst.ip, r.destination, 4);
    if (m->name && m->namelen)
        memcpy((void *)m->name, &dst, m->namelen < sizeof dst ? m->namelen : sizeof dst);
    m->namelen = m->name ? sizeof dst : 0;
    m->flags |= 0x2000;
    struct {
        unsigned error;
        unsigned char origin, type, code, pad;
        unsigned info, data;
        struct ip_address offender;
    } body = { .error = r.error, .origin = 2, .type = 3, .code = r.code,
               .info = r.mtu, .offender.family = 2 };
    memcpy(body.offender.ip, r.offender, 4);
    size_t header = control_size(io->compat), n = header + sizeof body;
    if (m->controllen < n) m->flags |= MSG_CTRUNC;
    if (m->controllen < header) { m->controllen = 0; return 0; }
    if (n > m->controllen) n = m->controllen;
    struct control_header h = { n, 0, 11 };
    struct control32 h32 = { n, 0, 11 };
    memcpy((void *)m->control, io->compat ? (void *)&h32 : (void *)&h, header);
    memcpy((void *)(m->control + header), &body, n - header);
    m->controllen = n;
    return 0; /* The ICMP quote may contain only the original UDP header. */
}

/* Linux SO_{RCV,SND}TIMEO_OLD (20/21) uses a pair of longs from the
   caller's ABI. _NEW (66/67) always uses two signed 64-bit fields. */
static int ip_timeout(struct file *f, int set, int opt, unsigned long value,
                      unsigned long len)
{
    int narrow = opt < 66 && runtime_is_compat();
    int writing = opt & 1;
    int32_t small[2];
    int64_t tv[2];
    unsigned width = narrow ? sizeof small : sizeof tv;
    if (set) {
        if ((int)len < (int)width) return -EINVAL;
        if (!user_ok(value, width)) return -EFAULT;
        if (narrow) {
            memcpy(small, (const void *)value, width);
            tv[0] = small[0]; tv[1] = small[1];
        } else memcpy(tv, (const void *)value, width);
        if (tv[1] < 0 || tv[1] >= 1000000) return -33; /* EDOM */
        if (tv[0] < 0) return -EINVAL;
        long ms = (tv[1] + 999) / 1000;
        if (tv[0] > (INT64_MAX - ms) / 1000) return -75; /* EOVERFLOW */
        long result = inet_timeout_ms(f->inet.id, writing, tv[0] * 1000 + ms);
        return result < 0 ? (int)result : 0;
    }
    unsigned cap;
    if (!user_writable(len, sizeof cap)) return -EFAULT;
    memcpy(&cap, (const void *)len, sizeof cap);
    if ((int)cap < 0) return -EINVAL;
    if (cap > width) cap = width;
    if (cap && !user_writable(value, cap)) return -EFAULT;
    long ms = inet_timeout_ms(f->inet.id, writing, -1);
    if (ms < 0) return (int)ms;
    tv[0] = ms / 1000; tv[1] = ms % 1000 * 1000;
    if (narrow) {
        if (tv[0] > INT32_MAX) return -75;
        small[0] = tv[0]; small[1] = tv[1];
    }
    if (cap) memcpy((void *)value, narrow ? (void *)small : (void *)tv, cap);
    memcpy((void *)len, &cap, sizeof cap);
    return 0;
}

static int ip_option(struct file *f, int set, int level, int opt, unsigned long value,
                     unsigned long len)
{
    if (level == 1 && opt == 13) { /* SO_LINGER, same two ints on i386 */
        struct inet_linger setting;
        _Static_assert(sizeof setting == 8, "Linux struct linger");
        if (set) {
            if (len < sizeof setting) return -EINVAL;
            if (!user_ok(value, sizeof setting)) return -EFAULT;
            memcpy(&setting, (const void *)value, sizeof setting);
            return inet_linger_option(f->inet.id, 1, &setting);
        }
        unsigned cap;
        if (!user_writable(len, sizeof cap)) return -EFAULT;
        memcpy(&cap, (const void *)len, sizeof cap);
        if ((int)cap < 0) return -EINVAL;
        if (cap > sizeof setting) cap = sizeof setting;
        if (cap && !user_writable(value, cap)) return -EFAULT;
        TRY(inet_linger_option(f->inet.id, 0, &setting));
        if (cap) memcpy((void *)value, &setting, cap);
        memcpy((void *)len, &cap, sizeof cap);
        return 0;
    }
    if (level == 1 && (opt == 20 || opt == 21 || opt == 66 || opt == 67))
        return ip_timeout(f, set, opt, value, len);
    unsigned cap;
    int result = 0;
    if (set) {
        if (!level && opt == 10) { /* IP_MTU_DISCOVER accepts a byte or an int. */
            if (!len) return -EINVAL;
            unsigned n = len < sizeof result ? 1 : sizeof result;
            if (!user_ok(value, n)) return -EFAULT;
            memcpy(&result, (const void *)value, n);
            return inet_ip_mtu(f->inet.id, opt, 1, result);
        }
        if (len < sizeof result) return -EINVAL;
        if (!user_ok(value, sizeof result)) return -EFAULT;
        memcpy(&result, (const void *)value, sizeof result);
        if (level == 1 && opt == 12) { /* SO_PRIORITY, Linux v6.12 net/core/sock.c */
            /* Namespace root never acquires privileges over the global NIC. */
            if ((unsigned)result > 6 && process_uid()) return -EPERM;
            return inet_priority(f->inet.id, 1, &result);
        }
        if (!level && opt == 11) { /* IP_RECVERR, requested by glibc's DNS resolver */
            TRY(inet_recverr(f->inet.id, !!result));
            return 0;
        }
        if (level == 6 || (level == 1 && (opt == 9 ||
            ((opt == 2 || opt == 7 || opt == 8) && f->inet.type == SOCK_STREAM))))
            return inet_tcp_option(f->inet.id, level, opt, 1, result);
        /* Datagram queues have a fixed number of packet slots. */
        if (level == 1 && (opt == 7 || opt == 8) && result > 0) return 0;
        return -ENOPROTOOPT;
    }
    if (!user_writable(len, sizeof cap)) return -EFAULT;
    memcpy(&cap, (const void *)len, sizeof cap);
    if ((int)cap < 0) return -EINVAL;
    if (level == 6 && opt == 11) { /* IPPROTO_TCP, TCP_INFO */
        struct inet_tcp_info info;
        TRY(inet_tcp_info(f->inet.id, &info));
        if (cap > sizeof info) cap = sizeof info;
        if (cap && !user_writable(value, cap)) return -EFAULT;
        if (cap) memcpy((void *)value, &info, cap);
        memcpy((void *)len, &cap, sizeof cap);
        return 0;
    }
    if (!level && opt == 10 && cap && cap < sizeof result) cap = 1;
    if (cap > sizeof result) cap = sizeof result;
    if (cap && !user_writable(value, cap)) return -EFAULT;
    if (!level && (opt == 10 || opt == 14)) {
        result = inet_ip_mtu(f->inet.id, opt, 0, 0);
        if (result < 0) return result;
    } else if (!level && opt == 11) {
        result = inet_recverr(f->inet.id, -1);
        if (result < 0) return result;
    } else if (level == 6 || (level == 1 && (opt == 2 || opt == 7 || opt == 8 || opt == 9 || opt == 30) &&
                             f->inet.type == SOCK_STREAM)) {
        result = inet_tcp_option(f->inet.id, level, opt, 0, 0);
        if (result < 0) return result;
    } else if (level == 1) {
        switch (opt) {
        case 3: result = f->inet.type; break;
        case 4: result = inet_error(f->inet.id); break;
        case 7: case 8: result = 65536; break;
        case 9: case 30: break; /* SO_KEEPALIVE, SO_ACCEPTCONN */
        case 12: TRY(inet_priority(f->inet.id, 0, &result)); break;
        case 38: result = f->inet.type == SOCK_STREAM ? 6 : 17; break;
        case 39: result = 2; break;
        default: return -ENOPROTOOPT;
        }
    } else return -ENOPROTOOPT;
    if (cap) memcpy((void *)value, &result, cap);
    memcpy((void *)len, &cap, sizeof cap);
    return 0;
}

/* i386 sendmmsg, both direct and via socketcall(20). The ABI has no
 * padding after msg_len. Validate each result field before enqueueing
 * its datagram. An error after a successful prefix, including VFS_RETRY,
 * must return that prefix rather than send it again on a scheduler retry. */
long vfs_compat_sendmmsg(int fd, unsigned long addr, unsigned count, unsigned flags)
{
    struct multi32 { struct message32 hdr; uint32_t length; };
    _Static_assert(sizeof(struct multi32) == 32 && offsetof(struct multi32, length) == 28,
                   "Linux i386 mmsghdr");
    struct file *f = get(fd);
    if (!f) return -EBADF;
    if (f->kind != INET_NODE) return f->kind == SOCKET_NODE ? -EOPNOTSUPP : -ENOTSOCK;
    if (f->inet.type != SOCK_DGRAM || (flags & ~(MSG_DONTWAIT | MSG_NOSIGNAL | 0x800u)))
        return -EOPNOTSUPP;
    if (count > 1024) count = 1024;
    for (unsigned i = 0; i < count; ++i, addr += sizeof(struct multi32)) {
        unsigned long dst = addr + offsetof(struct multi32, length);
        if (addr > UINT32_MAX - (sizeof(struct multi32) - 1) ||
            !user_writable(dst, sizeof(uint32_t))) return i ? (long)i : -EFAULT;
        long rc = vfs_compat_msg(fd, addr, flags, 1);
        if (rc < 0) return i ? (long)i : rc;
        uint32_t sent = rc;
        memcpy((void *)dst, &sent, sizeof sent);
    }
    return count;
}

static long ip_call(long nr, struct file *f, unsigned long b, unsigned long c,
                    unsigned long d, unsigned long e, unsigned long h)
{
    int id = f->inet.id;
    inet_pump();
    switch (nr) {
    case 50: return inet_listen(id, (unsigned)b);
    case 43: case 288: { /* accept, accept4 */
        unsigned flags = nr == 288 ? (unsigned)d : 0;
        if (flags & ~(CLOEXEC | NONBLOCK)) return -EINVAL;
        unsigned n = 0, port;
        struct ip_address a = {.family = 2};
        if (b) TRY(ip_output_size(b, c, &n));
        /* Do not consume a queued connection if the fd table is full. */
        int fd = free_fd(0);
        struct file *next = free_file();
        if (fd < 0 || !next) return -EMFILE;
        int child = inet_accept(id, a.ip, &port);
        ep_after_io(f, child, 0);
        if (child == -EAGAIN) return ip_retry(f, 0, 0, child);
        if (child < 0) return child;
        if (b) {
            a.port[0] = port >> 8;
            a.port[1] = port;
            if (n) memcpy((void *)b, &a, n);
            n = sizeof a;
            memcpy((void *)c, &n, sizeof n);
        }
        return ip_install(fd, next, child, SOCK_STREAM, flags);
    }
    case 42: case 49: {
        if (nr == 42 && f->inet.type == SOCK_DGRAM) {
            uint16_t family;
            if (c < sizeof family || c > 128) return -EINVAL;
            if (!user_ok(b, c)) return -EFAULT;
            memcpy(&family, (const void *)b, sizeof family);
            if (!family) { /* AF_UNSPEC */
                int rc = inet_udp_disconnect(id);
                return rc == -EAGAIN ? ip_retry(f, 1, 0, rc) : rc;
            }
        }
        struct ip_address a;
        TRY(ip_in(b, c, &a));
        if (nr == 49) return inet_bind(id, a.ip, ip_port(&a));
        int rc = inet_connect(id, a.ip, ip_port(&a));
        if (rc == -EAGAIN) return ip_retry(f, 1, 0, rc);
        if (rc == -115) ++ipc->file_wakes[f - files].output;
        return rc == -115 || rc == -114 ? ip_retry(f, 1, 0, rc) : rc;
    }
    case 44: case 45: {
        int writing = nr == 44;
        if (c && !(writing ? user_ok : user_writable)(b, c)) return -EFAULT;
        struct message m = {.name = e};
        struct vector v = {b, c};
        if (writing) m.namelen = h;
        else if (e) TRY(ip_output_size(e, h, &m.namelen));
        long rc = ip_vectors(f, &v, 1, c, writing, d, &m);
        if (!writing && e && rc >= 0) memcpy((void *)h, &m.namelen, sizeof m.namelen);
        return rc;
    }
    case 46: case 47: return socket_message(f, b, c, nr == 46);
    case 48: return inet_shutdown(id, b);
    case 51: case 52: {
        struct ip_address a = {.family = 2};
        unsigned n, port;
        TRY(ip_output_size(b, c, &n));
        TRY(inet_name(id, nr == 52, a.ip, &port));
        a.port[0] = port >> 8;
        a.port[1] = port;
        if (n) memcpy((void *)b, &a, n);
        n = sizeof a;
        memcpy((void *)c, &n, sizeof n);
        return 0;
    }
    case 54: case 55: return ip_option(f, nr == 54, b, c, d, e);
    case 307: { /* sendmmsg on amd64: preserve a successfully sent prefix. */
        struct multi { struct message hdr; unsigned length, reserved; };
        _Static_assert(sizeof(struct multi) == 64, "Linux mmsghdr");
        if (c > 1024) c = 1024;
        for (unsigned i = 0; i < c; ++i) {
            unsigned long off = i * sizeof(struct multi);
            if (b > ~0UL - off || !user_writable(b + off, sizeof(struct multi)))
                return i ? (long)i : -EFAULT;
            long rc = socket_message(f, b + off, d, 1);
            if (rc < 0) return i ? (long)i : rc;
            ((struct multi *)(b + off))->length = rc;
        }
        return c;
    }
    default: return -EOPNOTSUPP;
    }
}
