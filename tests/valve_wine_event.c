/* SPDX-License-Identifier: GPL-2.0-only */
/* Exercise Wine's native request ABI. Build against the very same generated
 * headers as the server. See Valve Wine 11 server/protocol.def, request.c,
 * thread.c and dlls/ntdll/unix/server.c (LGPL-2.1-or-later). */
#include "config.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>
#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "wine/server_protocol.h"

static int offer_pipe(int sock, int fd)
{
    /* Zero tid selects our first thread, before Wine assigns it a TID. */
    struct send_fd data = {.tid = 0, .fd = fd};
    union { struct cmsghdr align; char data[CMSG_SPACE(sizeof(int))]; } buf = {0};
    struct iovec vec = {&data, sizeof data};
    struct msghdr msg = {
        .msg_iov = &vec, .msg_iovlen = 1,
        .msg_control = buf.data, .msg_controllen = sizeof buf.data
    };
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof fd);
    memcpy(CMSG_DATA(c), &fd, sizeof fd);
    return sendmsg(sock, &msg, MSG_NOSIGNAL) == sizeof data;
}

static int read_exact(int fd, void *ptr, size_t count)
{
    while (count) {
        struct pollfd p = {fd, POLLIN, 0};
        if (poll(&p, 1, 4000) != 1 || !(p.revents & POLLIN)) return 0;
        ssize_t n = read(fd, ptr, count);
        if (n <= 0) return 0;
        ptr = (char *)ptr + n;
        count -= n;
    }
    return 1;
}

struct client {
    int send, receive;
    unsigned short machines[8];
    union generic_reply reply;
};

static int transact(struct client *c, union generic_request request, unsigned expected)
{
    union generic_reply *r = &c->reply;
    int op = request.request_header.req;
    if (write(c->send, &request, sizeof request) != sizeof request ||
        !read_exact(c->receive, r, sizeof *r)) return 0;
    if (r->reply_header.error != expected) {
        fprintf(stderr, "Wine request %d status %08x, expected %08x\n",
                op, r->reply_header.error, expected);
        return 0;
    }
    size_t n = r->reply_header.reply_size;
    if (op != REQ_init_first_thread) return n == 0;
    return n && n <= sizeof c->machines && !(n % sizeof c->machines[0]) &&
           read_exact(c->receive, c->machines, n) &&
           c->machines[0] == IMAGE_FILE_MACHINE_AMD64;
}

static int event_state(struct client *c, obj_handle_t h, int state)
{
    union generic_request request = {
        .query_event_request = {.__header.req = REQ_query_event, .handle = h}
    };
    return transact(c, request, 0) && c->reply.query_event_reply.manual_reset &&
           c->reply.query_event_reply.state == state;
}

#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "Wine event failure line %d: %s (errno %d)\n", \
            __LINE__, #test, errno); return 0; } } while (0)

/* Called in a short-lived client process so disconnect and actual Unix
 * process exit agree. No Wine thread ever refers to the test supervisor. */
int valve_test_event(int sock, int request_fd)
{
    int reply[2], wait[2];
    CHECK(!pipe2(reply, O_CLOEXEC) && !pipe2(wait, O_CLOEXEC));
    CHECK(offer_pipe(sock, reply[1]) && offer_pipe(sock, wait[1]));
    struct client c = {.send = request_fd, .receive = reply[0]};
    union generic_request init = {.init_first_thread_request = {
        .__header = {.req = REQ_init_first_thread, .reply_size = sizeof c.machines},
        .unix_pid = getpid(), .unix_tid = getpid(),
        .reply_fd = reply[1], .wait_fd = wait[1]
    }};
    CHECK(transact(&c, init, 0));
    close(reply[1]);
    close(wait[1]);
    CHECK(c.reply.init_first_thread_reply.pid && c.reply.init_first_thread_reply.tid);
    /* Wine's event_op is a server operation only in the absence of an
     * in-process sync device. Never issue it for ntsync or fsync objects. */
    CHECK(!c.reply.init_first_thread_reply.inproc_device);
    union generic_request create = {.create_event_request = {
        .__header.req = REQ_create_event, .access = EVENT_QUERY_STATE | EVENT_MODIFY_STATE,
        .manual_reset = 1, .initial_state = 0
    }};
    CHECK(transact(&c, create, 0));
    obj_handle_t h = c.reply.create_event_reply.handle;
    CHECK(h && event_state(&c, h, 0));
    union generic_request change = {.event_op_request = {
        .__header.req = REQ_event_op, .handle = h, .op = SET_EVENT
    }};
    CHECK(transact(&c, change, 0) && !c.reply.event_op_reply.state);
    CHECK(event_state(&c, h, 1));
    change.event_op_request.op = RESET_EVENT;
    CHECK(transact(&c, change, 0) && c.reply.event_op_reply.state);
    CHECK(event_state(&c, h, 0));
    union generic_request release = {.close_handle_request = {
        .__header.req = REQ_close_handle, .handle = h
    }};
    CHECK(transact(&c, release, 0));
    /* A second close must return STATUS_INVALID_HANDLE. */
    CHECK(transact(&c, release, STATUS_INVALID_HANDLE));
    close(reply[0]);
    close(wait[0]);
    return 1;
}
