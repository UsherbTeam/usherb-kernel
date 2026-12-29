/* SPDX-License-Identifier: GPL-2.0-only */
/* Byte rings shared by pipes and local sockets. Readers decide whether
 * to consume after copying, so a peek never changes the queue. */
struct vector { unsigned long base, len; };

/* Ring position and length are committed only after all copies finish.
 * This handles both a wraparound and iovecs shorter than the wrap. */
static void queue_copy(struct channel *q, char *buf, size_t n, size_t offset, int writing)
{
    size_t pos = (q->head + offset) % PIPE_SIZE;
    size_t first = PIPE_SIZE - pos;
    if (first > n) first = n;
    if (writing) {
        memcpy(q->data + pos, buf, first);
        memcpy(q->data, buf + first, n - first);
    } else {
        memcpy(buf, q->data + pos, first);
        memcpy(buf + first, q->data, n - first);
    }
}

static void queue_vectors(struct channel *q, const struct vector *iov, size_t iovlen,
                          size_t total, int writing)
{
    size_t done = 0;
    for (size_t i = 0; i < iovlen && done < total; ++i) {
        size_t n = iov[i].len;
        if (!n) continue;
        if (n > total - done) n = total - done;
        queue_copy(q, (char *)iov[i].base, n, done + (writing ? q->length : 0), writing);
        done += n;
    }
}

/* The caller has committed exactly n bytes, including any discarded
 * tail of a packet. Erase at most two spans, leaving unread bytes alone. */
static void queue_consume(struct channel *q, size_t n)
{
    if (!n) return;
    size_t first = PIPE_SIZE - q->head;
    if (first > n) first = n;
    memset(q->data + q->head, 0, first);
    if (n > first) memset(q->data, 0, n - first);
    q->head = (q->head + n) % PIPE_SIZE;
    q->length -= n;
}

static void queue_discard(struct channel *q)
{
    queue_consume(q, q->length);
    q->head = 0;
}
