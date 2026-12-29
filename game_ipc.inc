/* SPDX-License-Identifier: GPL-2.0-only */
/* Included by vfs.c on Native only. process.c has already excluded every
 * live group of the selected profile, including orphaned descendants and
 * exited leaders with live threads.
 * No task switch can occur between that check, this sweep and handoff.
 * The current caller is still in its OLD domain. Never resolve a Home
 * path or act on its Xauthority grant on behalf of a retired profile. */

static int profile_ipc_pinned(int retired)
{
    /* A blocked syscall is a separate pin, including a FIFO open that
     * has not yet been published in its caller's descriptor table. */
    for (unsigned i = 0; i < VFS_SLOTS; ++i) {
        const struct pending_send *p = &ipc->pending[i];
        const struct sem_wait *w = &ipc->sem_waits[i];
        if ((p->saved && p->ipc_uid == retired) ||
            (w->id && w->ipc_uid == retired)) return 1;
    }
    for (unsigned i = 0; i < IN_GROUPS; ++i)
        if (table->notify[i].next && table->notify[i].uid == retired) return 1;

    /* reaches_socket rejects SCM_RIGHTS cycles before enqueue. The last
     * close drains acyclic chains, including unaccepted connections. Never
     * forcibly release a surviving socket: a queued fd can own another
     * object's last pin. A pathname can outlive its endpoint. */
    if (ipc->nclosing) return 1;
    for (unsigned i = 0; i < NSOCK; ++i) {
        const struct endpoint *s = &ipc->endpoints[i];
        if (s->ipc_uid == retired &&
            (s->state != UNUSED || s->batches || s->waiting || s->rx.length)) return 1;
        const struct binding *b = &ipc->bindings[i];
        if (b->uid == retired && (b->owner || (b->path[0] && m_busy(b->path)))) return 1;
    }
    for (unsigned i = 0; i < NOPEN; ++i) {
        const struct file *f = &files[i];
        if (!f->refs) continue;
        if (f->kind == SHM_NODE && ipc->shared[f->shm].ipc_uid == retired) return 1;
        if (f->kind == SOCKET_PATH_NODE) {
            const struct binding *b = bound_name(f->path);
            if (b && b->uid == retired) return 1;
        }
    }
    for (unsigned i = 0; i < NPIPE; ++i) {
        const struct fifo *f = &table->fifos[i];
        if (!f->ino || f->ipc_uid != retired) continue;
        const struct channel *q = &ipc->pipes[i];
        if (q->readers || q->writers || q->length > PIPE_SIZE ||
            (f->path[0] && m_busy(f->path))) return 1;
    }
    for (unsigned i = 0; i < COUNT(table->links); ++i) {
        const struct guest_link *l = &table->links[i];
        if (l->ipc_uid == retired && l->path[0] && m_busy(l->path)) return 1;
    }

    /* Names and SysV IDs pin one extent each. Anonymous files, mappings,
     * unlinked descriptions and disk caches must have no remaining pins.
     * A recycled slot can still contain stale metadata for an older name:
     * use only live names and IDs, and check the extent owner separately. */
    for (unsigned i = 0; i < SHM_COUNT; ++i) {
        const struct shared_file *m = &ipc->shared[i];
        const struct posix_key *n = &table->names[i];
        const struct segment *s = &segments[i];
        int named = n->name[0] && n->uid == retired;
        int segment = s->id && s->uid == retired;
        if (!named && !segment) {
            if (m->ipc_uid == retired && (m->open || m->maps)) return 1;
            continue;
        }
        if ((n->name[0] && s->id) || m->ipc_uid != retired ||
            m->open != 1 || m->maps || m->home_node || m->home_writers || m->writer ||
            m->length > SHM_MAX || m->length > SHM_BYTES) return 1;
        if (m->length && shm_conflict(m, m->first, shm_pages(m->length))) return 1;
    }
    return 0;
}

int vfs_clear_profile_ipc(int domain)
{
    int retired;
    if (domain == DOMAIN_STEAM) retired = STEAM_IPC_OWNER;
    else if (domain == DOMAIN_GAME) retired = GAME_IPC_OWNER;
    else return -EINVAL;

    /* Complete all checks before changing a single object. A confirmed
     * game may still have the client's read-only payload open after the
     * sender exited. Its last close, never this sweep, releases the pin. */
    if (profile_ipc_pinned(retired)) return -EBUSY;
    for (unsigned i = 0; i < SHM_COUNT; ++i) {
        struct shared_file *m = &ipc->shared[i];
        if (m->open && m->ipc_uid == retired) {
            /* Only still-pinned extents are ours to overwrite. An idle
             * slot's old physical pages may already belong to another UID. */
            if (m->length)
                memset((void *)shm_address(i), 0, (size_t)shm_pages(m->length) * SHM_PAGE);
            memset(m, 0, sizeof *m);
        }
        if (segments[i].uid == retired) memset(&segments[i], 0, sizeof segments[i]);
        if (table->names[i].uid == retired)
            memset(&table->names[i], 0, sizeof table->names[i]);
    }
    /* Preserve global ID sequences and all other profiles' keys. */
    for (unsigned i = 0; i < SEM_SETS; ++i)
        if (ipc->sems[i].uid == retired) memset(&ipc->sems[i], 0, sizeof ipc->sems[i]);
    for (unsigned i = 0; i < NSOCK; ++i)
        if (ipc->bindings[i].uid == retired)
            memset(&ipc->bindings[i], 0, sizeof ipc->bindings[i]);
    for (unsigned i = 0; i < NPIPE; ++i) {
        struct fifo *f = &table->fifos[i];
        if (!f->ino || f->ipc_uid != retired) continue;
        fifo_idle(&ipc->pipes[i]);
        memset(f, 0, sizeof *f);
    }
    /* Legacy RAM-only links. Never follow one or change an on-disk link. */
    for (unsigned i = 0; i < COUNT(table->links); ++i)
        if (table->links[i].ipc_uid == retired)
            memset(&table->links[i], 0, sizeof table->links[i]);
    return 0;
}
