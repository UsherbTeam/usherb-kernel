/* SPDX-License-Identifier: GPL-2.0-only */
/* Included by vfs.c on Native only. process.c has already excluded every
 * live GAME group, including orphans and exited leaders with live threads.
 * No task switch can occur between that check, this sweep and handoff.
 * The current caller is still in its OLD domain. Never resolve a Home
 * path or act on its Xauthority grant on behalf of the retired game. */

static int game_ipc_pinned(void)
{
    /* A blocked syscall is a separate pin, including a FIFO open that
     * has not yet been published in its caller's descriptor table. */
    for (unsigned i = 0; i < VFS_SLOTS; ++i) {
        const struct pending_send *p = &ipc->pending[i];
        const struct sem_wait *w = &ipc->sem_waits[i];
        if ((p->saved && p->ipc_uid == GAME_IPC_OWNER) ||
            (w->id && w->ipc_uid == GAME_IPC_OWNER)) return 1;
    }
    for (unsigned i = 0; i < IN_GROUPS; ++i)
        if (table->notify[i].next && table->notify[i].uid == GAME_IPC_OWNER) return 1;

    /* reaches_socket rejects SCM_RIGHTS cycles before enqueue. The last
     * close drains acyclic chains, including unaccepted connections. Never
     * forcibly release a surviving socket: a queued fd can own another
     * object's last pin. A pathname can outlive its endpoint. */
    if (ipc->nclosing) return 1;
    for (unsigned i = 0; i < NSOCK; ++i) {
        const struct endpoint *s = &ipc->endpoints[i];
        if (s->ipc_uid == GAME_IPC_OWNER &&
            (s->state != UNUSED || s->batches || s->waiting || s->rx.length)) return 1;
        const struct binding *b = &ipc->bindings[i];
        if (b->uid == GAME_IPC_OWNER && (b->owner || (b->path[0] && m_busy(b->path)))) return 1;
    }
    for (unsigned i = 0; i < NOPEN; ++i) {
        const struct file *f = &files[i];
        if (!f->refs) continue;
        if (f->kind == SHM_NODE && ipc->shared[f->shm].ipc_uid == GAME_IPC_OWNER) return 1;
        if (f->kind == SOCKET_PATH_NODE) {
            const struct binding *b = bound_name(f->path);
            if (b && b->uid == GAME_IPC_OWNER) return 1;
        }
    }
    for (unsigned i = 0; i < NPIPE; ++i) {
        const struct fifo *f = &table->fifos[i];
        if (!f->ino || f->ipc_uid != GAME_IPC_OWNER) continue;
        const struct channel *q = &ipc->pipes[i];
        if (q->readers || q->writers || q->length > PIPE_SIZE ||
            (f->path[0] && m_busy(f->path))) return 1;
    }
    for (unsigned i = 0; i < COUNT(table->links); ++i) {
        const struct guest_link *l = &table->links[i];
        if (l->ipc_uid == GAME_IPC_OWNER && l->path[0] && m_busy(l->path)) return 1;
    }

    /* Names and SysV IDs pin one extent each. Anonymous files, mappings,
     * unlinked descriptions and disk caches must have no remaining pins.
     * A recycled slot can still contain stale metadata for an older name:
     * use only live names and IDs, and check the extent owner separately. */
    for (unsigned i = 0; i < SHM_COUNT; ++i) {
        const struct shared_file *m = &ipc->shared[i];
        const struct posix_key *n = &table->names[i];
        const struct segment *s = &segments[i];
        int named = n->name[0] && n->uid == GAME_IPC_OWNER;
        int segment = s->id && s->uid == GAME_IPC_OWNER;
        if (!named && !segment) {
            if (m->ipc_uid == GAME_IPC_OWNER && (m->open || m->maps)) return 1;
            continue;
        }
        if ((n->name[0] && s->id) || m->ipc_uid != GAME_IPC_OWNER ||
            m->open != 1 || m->maps || m->home_node || m->home_writers || m->writer ||
            m->length > SHM_MAX || m->length > SHM_BYTES) return 1;
        if (m->length && shm_conflict(m, m->first, shm_pages(m->length))) return 1;
    }
    return 0;
}

int vfs_clear_game_ipc(void)
{
    /* Complete every fallible check before changing a single object. */
    if (game_ipc_pinned()) return -EBUSY;
    for (unsigned i = 0; i < SHM_COUNT; ++i) {
        struct shared_file *m = &ipc->shared[i];
        if (m->open && m->ipc_uid == GAME_IPC_OWNER) {
            /* Only still-pinned extents are ours to overwrite. An idle
             * slot's old physical pages may already belong to another UID. */
            if (m->length)
                memset((void *)shm_address(i), 0, (size_t)shm_pages(m->length) * SHM_PAGE);
            memset(m, 0, sizeof *m);
        }
        if (segments[i].uid == GAME_IPC_OWNER) memset(&segments[i], 0, sizeof segments[i]);
        if (table->names[i].uid == GAME_IPC_OWNER)
            memset(&table->names[i], 0, sizeof table->names[i]);
    }
    /* Preserve global ID sequences and all other profiles' keys. */
    for (unsigned i = 0; i < SEM_SETS; ++i)
        if (ipc->sems[i].uid == GAME_IPC_OWNER) memset(&ipc->sems[i], 0, sizeof ipc->sems[i]);
    for (unsigned i = 0; i < NSOCK; ++i)
        if (ipc->bindings[i].uid == GAME_IPC_OWNER)
            memset(&ipc->bindings[i], 0, sizeof ipc->bindings[i]);
    for (unsigned i = 0; i < NPIPE; ++i) {
        struct fifo *f = &table->fifos[i];
        if (!f->ino || f->ipc_uid != GAME_IPC_OWNER) continue;
        fifo_idle(&ipc->pipes[i]);
        memset(f, 0, sizeof *f);
    }
    /* Legacy RAM-only links. Never follow one or change an on-disk link. */
    for (unsigned i = 0; i < COUNT(table->links); ++i)
        if (table->links[i].ipc_uid == GAME_IPC_OWNER)
            memset(&table->links[i], 0, sizeof table->links[i]);
    return 0;
}
