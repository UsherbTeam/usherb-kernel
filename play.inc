/* SPDX-License-Identifier: GPL-2.0-only */
/* Single-seat game handoff. Invocations are serialized by the kernel,
   including the transition that replaces the receiver's file table.
   The owner and viewer slots are cleared before either can be reused. */
#include "sha256.h"

struct play_approval { unsigned app, folder, network; SHA256_HASH digest; };
static struct play_approval play_allow[16];
static unsigned play_generation;
static struct {
    unsigned sender, viewer, app, result, network;
} play_request;

static int play_seat(void)
{
    return active && (!process_uid() || process_console_user()) &&
           !credentials[active].ns && !pid_ns[active] && !process_netns() && !process_mntns();
}

static void play_departure(unsigned group, int status)
{
    if (!group || !play_request.sender) return;
    if (group == play_request.sender) {
        vfs_play_drop();
        memset(&play_request, 0, sizeof play_request);
    } else if (group == play_request.viewer) {
        unsigned sig = (unsigned)status & 127;
        play_request.result = USHERB_PLAY_DONE + (sig ? 128 + sig : ((unsigned)status >> 8 & 255));
        play_request.viewer = 0;
    }
}

static const struct play_approval *play_allowed(word app)
{
    if (!app || app >= 0xffffffffUL) return NULL;
    for (unsigned i = 0; i < sizeof play_allow / sizeof *play_allow; ++i)
        if (play_allow[i].app == app) return &play_allow[i];
    return NULL;
}

/* The trusted console creates two fresh children and a one-way pipe.
   This is independent of normal application launch and consumes no
   window ticket. A game, Steam, or a child of either cannot opt in.
   Both sides stay offline, including for grants with --network. */
static long play_stage(word app, word operation, word fd)
{
    if (!play_seat() || !play_allowed(app)) return -1;
    if (play_request.sender) return -16;
    if (operation == USHERB_STAGE_CHECK) {
        if (fd) return -22;
    } else {
        if (operation != USHERB_STAGE_SEND && operation != USHERB_STAGE_RECEIVE) return -22;
        if (fd < 3 || fd >= VFS_FD_LIMIT) return -9;
    }
    if (next_ns_ino == UINT32_MAX) return -28;
    int sender = operation == USHERB_STAGE_SEND;
    long rc = enter_profile(-1, -1, 0, sender ? DOMAIN_STEAM : DOMAIN_GAME,
                            sender ? 0 : (unsigned)app, (int)fd);
    if (rc < 0) return rc;
    install_namespaces(active, &(struct new_namespaces){ .net = 1 });
    return 0;
}

/* A hint to the client-side snapshotter. The final submission always
   rechecks the current grant and the SHA-256 of the entire sealed file. */
static long play_is_folder(word app)
{
    if (!process_steam() || !process_private_tmp()) return -1;
    const struct play_approval *allowed = play_allowed(app);
    return allowed && allowed->folder;
}

static long play_approve(word app, word digest, word folder, unsigned network)
{
    /* Approval is local, volatile, and tied to both AppID and exact bytes.
       Zero belongs solely to the bundled offline desktop check. */
    if (!play_seat() || !app || app >= 0xffffffffUL) return -1;
    if (folder > 1 || (network && !digest)) return -22;
    struct play_approval *slot = NULL;
    for (unsigned i = 0; i < sizeof play_allow / sizeof *play_allow; ++i) {
        if (play_allow[i].app == app) { slot = &play_allow[i]; break; }
        if (!play_allow[i].app && !slot) slot = &play_allow[i];
    }
    if (!slot) return -28;
    if (digest && !user_ok(digest, SHA256_HASH_SIZE)) return -14;
    if (play_request.sender && play_request.app == app &&
        !play_request.viewer && !play_request.result) {
        vfs_play_drop();
        play_request.result = USHERB_PLAY_DONE + 126;
    }
    memset(slot, 0, sizeof *slot);
    if (digest) {
        slot->app = (unsigned)app;
        slot->folder = folder;
        slot->network = network;
        memcpy(slot->digest.bytes, (const void *)digest, SHA256_HASH_SIZE);
    }
    return 0;
}

static long play_offer(word app, word fd)
{
    if (!process_steam() || !process_private_tmp() || !active ||
        active != current.leader || credentials[active].ns || pid_ns[active] ||
        process_netns() || process_mntns()) return -1;
    if (play_request.sender) return -16;
    if (play_generation >= 0x7fffffffu) return -75;
    if (fd >= VFS_FD_LIMIT || app >= 0xffffffffUL) return -22;
    const unsigned char *p;
    unsigned long size;
    int rc = vfs_play_image(fd, &p, &size);
    if (rc < 0) return rc;
    const struct play_approval *allowed = play_allowed(app);
    if (app && !allowed) return -13;
    if (allowed && allowed->folder) {
        /* No ZIP parser in the kernel. A complete user-approved sealed
           image is checked again by the isolated unprivileged receiver. */
        if (memcmp(p, "PK\003\004", 4)) return -8;
    } else {
        /* DOS header, bounded PE header, executable image, no DLL,
           AMD64 and PE32+. Wine handles the rest of the PE format. */
        if (size > USHERB_PLAY_EXE_MAX) return -27;
        unsigned off;
        memcpy(&off, p + 60, sizeof off);
        if (p[0] != 'M' || p[1] != 'Z' || off < 64 || off > size - 96 ||
            memcmp(p + off, "PE\0\0\144\206", 6) ||
            !(p[off+22] & 2) || (p[off+23] & 32) ||
            p[off+24] != 11 || p[off+25] != 2) return -8;
    }
    if (allowed) {
        SHA256_HASH actual;
        Sha256Calculate(p, size, &actual);
        if (memcmp(&actual, &allowed->digest, sizeof actual)) return -13;
    } else {
        unsigned long bytes;
        const unsigned char *sample = pkg_lookup("/usr/lib/wine/x86_64-windows/gdi.exe", &bytes);
        if (!sample || bytes != size || memcmp(sample, p, size)) return -13;
    }
    rc = vfs_play_pin(fd);
    if (rc < 0) return rc;
    ++play_generation;
    play_request.sender = active;
    play_request.app = app;
    play_request.network = allowed && allowed->network;
    return 0;
}

static int play_ready(void)
{
    return play_request.sender && !play_request.viewer && !play_request.result;
}

static long play_preview(void)
{
    if (!play_seat()) return -1;
    return play_ready() ? (long)(((word)play_generation << 32) | play_request.app) : 0;
}

static long play_network(word ticket)
{
    long shown = play_preview();
    if (shown < 0) return shown;
    if (!shown || (word)shown != ticket) return -2;
    return play_request.network;
}

static long play_claim(word surface, word events, word ticket)
{
    long shown = play_preview();
    if (shown < 0) return shown;
    if (!shown || (word)shown != ticket) return -2;
    if (surface < 3 || surface >= VFS_FD_LIMIT || events < 3 || events >= VFS_FD_LIMIT) return -9;
    if (!play_request.network && next_ns_ino == UINT32_MAX) return -28;
    int rc = enter_desktop((int)surface, (int)events, 0, DOMAIN_GAME, play_request.app);
    if (rc < 0) return rc;
    /* All inherited sockets were closed by the transition. A distinct
       netns retains loopback and abstract Unix sockets for Wine/X11.
       Steam stays on its original network. Changing a later grant must
       never reconfigure the running process or one of its descendants. */
    if (!play_request.network)
        install_namespaces(active, &(struct new_namespaces){ .net = 1 });
    vfs_play_claim();
    play_request.viewer = active;
    return play_request.app;
}

static long play_status(void)
{
    if (!process_steam() || !active || active != play_request.sender) return -1;
    unsigned result = play_request.result;
    if (!result) return play_request.viewer ? 1 : 0;
    memset(&play_request, 0, sizeof play_request);
    return result;
}
