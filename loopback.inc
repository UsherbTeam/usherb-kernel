/* SPDX-License-Identifier: GPL-2.0-only */
/* IPv4 loopback for local application services. Only connect_local()
   can enqueue a connection. Incoming VM network packets never select
   these slots. The listener owns pending server ends until accept. */

static struct client *local_partner(const struct client *s)
{
    if (!s->tcp.partner) return NULL;
    struct client *t = client(s->tcp.partner - 1);
    if (!t || t->netns != s->netns || t->profile != s->profile || t->phase != CONNECTED_LOCAL ||
        t->tcp.partner != (unsigned)(s - pool->slots) + 1) return NULL;
    return t;
}

unsigned long inet_generation(int id, int writing)
{
    const struct client *s = client(id);
    if (!s) return 0;
    if (s->type == DGRAM) return writing ? 0 : s->udp.readable;
    return writing ? s->tcp.writable : s->tcp.readable;
}

/* A DNS probe or local game datagram must not go to the gateway.
 * Route only within the sender's original namespace, including when its
 * socket was inherited by a child. UDP preserves datagram boundaries.
 * As on Linux, a full receive queue does not block the remote writer. */
static int send_udp_local(struct client *s, const void *data, unsigned len,
                          const byte *ip, unsigned port)
{
    if (s->bound_ip && !s->udp.loop_ip[0]) return -101;
    if (!s->port) s->port = ephemeral(DGRAM, s->netns);
    if (!s->port) return -11;
    const byte *src = s->udp.loop_ip[0] ? s->udp.loop_ip : loop_source;
    for (unsigned i = 0; i < CLIENTS; ++i) {
        struct client *t = &pool->slots[i];
        if (t->type != DGRAM || t->detached || t->netns != s->netns || t->profile != s->profile || t->port != port)
            continue;
        if (t->udp.loop_ip[0]) {
            if (memcmp(ip, t->udp.loop_ip, 4)) continue;
        } else if (t->bound_ip || (t->phase == ESTABLISHED && memcmp(ip, loop_source, 4))) continue;
        if ((t->remote && t->remote != s->port) ||
            (t->phase == ESTABLISHED && memcmp(src, t->peer.ip, 4))) continue;
        if (t->rd) return (int)len;
        struct datagram *d = enqueue(&t->udp.in);
        if (d) {
            memcpy(d->ip, src, 4);
            d->port = s->port;
            d->length = len;
            if (len) memcpy(d->data, data, len);
            ++t->udp.readable;
        }
        return (int)len;
    }
    /* Mirror port-unreachable semantics. A send succeeds and the next
     * connected read or SO_ERROR consumes the asynchronous error. */
    if (s->remote || s->udp.recverr) s->error = 111; /* ECONNREFUSED */
    if (s->udp.recverr && s->udp.nerrors < QUEUE) {
        unsigned k = (s->udp.first_error + s->udp.nerrors++) % QUEUE;
        struct inet_report *r = &s->udp.errors[k];
        r->error = 111;
        r->code = 3;
        r->mtu = 0;
        r->port = port;
        memcpy(r->destination, ip, 4);
        memcpy(r->offender, ip, 4);
    }
    return (int)len;
}

int inet_listen(int id, unsigned backlog)
{
    struct client *s = client(id);
    if (!s) return -9;
    if (s->type != STREAM) return -95; /* EOPNOTSUPP */
    if (s->phase != IDLE && s->phase != LISTEN_LOCAL) return -22;
    /* A bind to the VM's NIC address does not silently start a server. */
    if (s->bound_ip && !s->tcp.loop_ip[0]) return -99;
    if (!s->port) s->port = ephemeral(STREAM, s->netns);
    if (!s->port) return -98;
    s->phase = LISTEN_LOCAL;
    s->tcp.backlog = smaller(backlog ? backlog : 1, LOCAL_BACKLOG);
    return 0;
}

static int connect_local(struct client *s, const byte ip[4], unsigned port)
{
    if (s->bound_ip && !s->tcp.loop_ip[0]) return -99;
    struct client *listener = NULL;
    for (unsigned i = 0; i < CLIENTS; ++i) {
        struct client *t = &pool->slots[i];
        if (t->netns != s->netns || t->profile != s->profile || t->type != STREAM ||
            t->phase != LISTEN_LOCAL || t->port != port) continue;
        if (t->bound_ip && memcmp(ip, t->tcp.loop_ip, 4)) continue;
        listener = t;
        break;
    }
    if (!listener) return -111; /* ECONNREFUSED */
    if (listener->tcp.pending >= listener->tcp.backlog) return -11;
    if (!s->port) s->port = ephemeral(STREAM, s->netns);
    if (!s->port) return -99;
    int id = inet_open_profile(STREAM, s->netns, s->profile);
    if (id < 0) return id;
    struct client *t = &pool->slots[id];
    t->tcp.accepted = 1;
    t->linger = listener->linger;
    t->timeout[0] = listener->timeout[0];
    t->timeout[1] = listener->timeout[1];
    t->tcp.rcvbuf = listener->tcp.rcvbuf;
    t->tcp.sndbuf = listener->tcp.sndbuf;
    t->tcp.reuse = listener->tcp.reuse;
    t->tcp.nodelay = listener->tcp.nodelay;
    t->mtu_mode = listener->mtu_mode;
    t->priority = listener->priority;
    t->tcp.keepalive = listener->tcp.keepalive;
    t->tcp.keepidle = listener->tcp.keepidle;
    t->tcp.keepintvl = listener->tcp.keepintvl;
    t->tcp.keepcnt = listener->tcp.keepcnt;
    t->tcp.user_timeout = listener->tcp.user_timeout;
    static const byte source[] = {127, 0, 0, 1};
    if (!s->tcp.loop_ip[0]) memcpy(s->tcp.loop_ip, source, 4);
    memcpy(s->peer.ip, ip, 4);
    memcpy(t->tcp.loop_ip, ip, 4);
    memcpy(t->peer.ip, s->tcp.loop_ip, 4);
    t->port = s->remote = port;
    t->remote = s->port;
    s->tcp.partner = (unsigned)id + 1;
    t->tcp.partner = (unsigned)(s - pool->slots) + 1;
    t->phase = s->phase = CONNECTED_LOCAL;
    listener->tcp.queue[(listener->tcp.head + listener->tcp.pending) % LOCAL_BACKLOG] = id;
    ++listener->tcp.pending;
    ++listener->tcp.readable;
    ++s->tcp.writable;
    return 0;
}

int inet_accept(int id, byte ip[4], unsigned *port)
{
    struct client *s = client(id);
    if (!s) return -9;
    if (s->type != STREAM) return -95;
    if (s->phase != LISTEN_LOCAL) return -22;
    if (!s->tcp.pending) return -11;
    unsigned slot = s->tcp.queue[s->tcp.head];
    struct client *t = &pool->slots[slot];
    s->tcp.head = (s->tcp.head + 1) % LOCAL_BACKLOG;
    --s->tcp.pending;
    if (ip) memcpy(ip, t->peer.ip, 4);
    if (port) *port = t->remote;
    return (int)slot;
}

static unsigned local_space(const struct client *s, const struct client *peer)
{
    unsigned cap = smaller(s->tcp.sndbuf, peer->tcp.rcvbuf);
    return peer->tcp.input.size >= cap ? 0 : cap - peer->tcp.input.size;
}

static int send_local(struct client *s, const void *buf, unsigned n)
{
    if (!n) return 0;
    struct client *t = local_partner(s);
    if (!t || t->rd) return -32; /* EPIPE */
    n = smaller(n, local_space(s, t));
    if (!n) return -11;
    struct ring *q = &t->tcp.input;
    ring_copy(q, q->size, (void *)buf, n, 1);
    q->size += n;
    ++t->tcp.readable;
    return (int)n;
}

static int shutdown_local(struct client *s, unsigned how)
{
    struct client *t = local_partner(s);
    if (how != 1 && !s->rd) {
        s->rd = 1;
        discard(&s->tcp.input, s->tcp.input.size);
        ++s->tcp.readable;
        if (t) ++t->tcp.writable;
    }
    if (how != 0 && !s->wr) {
        s->wr = 1;
        if (t) {
            t->tcp.got_fin = 1;
            ++t->tcp.readable;
        }
    }
    return 0;
}

/* Unlink both directions before releasing either slot. Bytes already
   queued in the peer remain readable before the following EOF/reset. */
static void release_local(struct client *s, int reset)
{
    struct client *t = local_partner(s);
    if (t) {
        t->tcp.partner = 0;
        t->tcp.got_fin = 1;
        if (reset) t->error = 104;
        ++t->tcp.readable;
        ++t->tcp.writable;
    }
    s->tcp.partner = 0;
    release_client(s);
}

static void close_local(struct client *s)
{
    if (s->phase == CONNECTED_LOCAL) {
        release_local(s, abort_on_close(s));
        return;
    }
    while (s->tcp.pending) {
        unsigned i = (s->tcp.head + --s->tcp.pending) % LOCAL_BACKLOG;
        release_local(&pool->slots[s->tcp.queue[i]], 1);
    }
    release_client(s);
}
