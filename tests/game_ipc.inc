/* SPDX-License-Identifier: GPL-2.0-only */
/* Included by play_grant.inc, after profile.inc. Only local synthetic
 * fixtures, including the one-byte Xauthority stand-in from xauth_test. */
#define GAME_TEST_KEY 0x757301
#define GAME_TEST_SHM "/dev/shm/usherb-game-ipc"
#define GAME_TEST_FIFO DESKTOP_RUN "/.game-ipc-fifo"
#define GAME_TEST_SOCKET DESKTOP_RUN "/.game-ipc-sock"
static const struct sockaddr_un game_abstract = {
    .sun_family = AF_UNIX, .sun_path = "\0usherb-game-ipc"
};

struct game_ipc_ids { int shm[2], sem[2]; };

static int game_ipc_empty(const struct game_ipc_ids *old)
{
    struct stat st;
    CHECK(identity() && syscall(USHERB_IS_GAME) == 1 && !syscall(USHERB_IS_STEAM));
    CHECK(open(GAME_TEST_SHM, O_RDONLY) < 0 && errno == ENOENT);
    CHECK(lstat(XA_FILE, &st) < 0 && errno == ENOENT);
    CHECK(lstat(GAME_TEST_FIFO, &st) < 0 && errno == ENOENT);
    CHECK(lstat(GAME_TEST_SOCKET, &st) < 0 && errno == ENOENT);
    CHECK(shmget(GAME_TEST_KEY, 0, 0) < 0 && errno == ENOENT);
    CHECK(semget(GAME_TEST_KEY, 0, 0) < 0 && errno == ENOENT);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(fd >= 0 && connect(fd, (const void *)&game_abstract, sizeof game_abstract) < 0 &&
          errno == ECONNREFUSED && !close(fd));
    if (old) {
        struct shmid_ds info;
        for (int j = 0; j < 2; ++j) {
            CHECK(shmctl(old->shm[j], IPC_STAT, &info) < 0 && errno == EINVAL);
            CHECK(semctl(old->sem[j], 0, GETVAL) < 0 && errno == EINVAL);
        }
    }
    return 0;
}

static int game_ipc_live(const struct game_ipc_ids *ids, char byte)
{
    struct stat st;
    CHECK(!profile_read(GAME_TEST_SHM, byte) && !profile_read(XA_FILE, byte));
    CHECK(!lstat(GAME_TEST_FIFO, &st) && S_ISFIFO(st.st_mode));
    CHECK(!lstat(GAME_TEST_SOCKET, &st) && S_ISSOCK(st.st_mode));
    CHECK(shmget(GAME_TEST_KEY, 0, 0) == ids->shm[0]);
    CHECK(semget(GAME_TEST_KEY, 0, 0) == ids->sem[0]);
    for (int j = 0; j < 2; ++j) {
        CHECK(semctl(ids->sem[j], 0, GETVAL) == byte);
        char *p = shmat(ids->shm[j], NULL, SHM_RDONLY);
        CHECK(p != (void *)-1 && p[0] == byte && !shmdt(p));
    }
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(fd >= 0 && bind(fd, (const void *)&game_abstract, sizeof game_abstract) < 0 &&
          errno == EADDRINUSE && !close(fd));
    return 0;
}

/* Leave live mappings, an unaccepted connection, a queued FIFO and a
 * chain of SCM_RIGHTS references for exit_group to drain. The persistent
 * keys and pathnames are deliberately left for the next handoff. */
static int game_ipc_seed(struct game_ipc_ids *ids, char byte)
{
    int auth = open(XA_FILE, X_AUTH_CREATE, 0600);
    CHECK(auth >= 0 && write(auth, &byte, 1) == 1 && !close(auth));
    int fd = open(GAME_TEST_SHM, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0 && !ftruncate(fd, 4097));
    char *map = mmap(NULL, 4097, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(map != MAP_FAILED && !map[0] && !map[4096]);
    map[0] = map[4096] = byte;
    for (int j = 0; j < 2; ++j) {
        int key = j ? IPC_PRIVATE : GAME_TEST_KEY;
        ids->shm[j] = shmget(key, 4096, IPC_CREAT | IPC_EXCL | 0600);
        ids->sem[j] = semget(key, 1, IPC_CREAT | IPC_EXCL | 0600);
        CHECK(ids->shm[j] >= 0 && ids->sem[j] >= 0);
        char *p = shmat(ids->shm[j], NULL, 0);
        CHECK(p != (void *)-1 && !p[0] && !semctl(ids->sem[j], 0, GETVAL));
        p[0] = byte;
        CHECK(!semctl(ids->sem[j], 0, SETVAL, (int)byte));
    }
    CHECK(!mkfifo(GAME_TEST_FIFO, 0600));
    int fifo = open(GAME_TEST_FIFO, O_RDWR | O_NONBLOCK);
    CHECK(fifo >= 0 && write(fifo, &byte, 1) == 1);
    struct sockaddr_un path = { .sun_family = AF_UNIX, .sun_path = GAME_TEST_SOCKET };
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(listener >= 0 && !bind(listener, (void *)&path, sizeof path) && !close(listener));
    listener = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(listener >= 0 && !bind(listener, (const void *)&game_abstract, sizeof game_abstract));
    int peer = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(peer >= 0 && !listen(listener, 2));
    CHECK(!connect(peer, (const void *)&game_abstract, sizeof game_abstract));
    CHECK(xauth_send(peer, fifo) == 1 && !close(fifo));

    int a[2], b[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, a) && !socketpair(AF_UNIX, SOCK_STREAM, 0, b));
    CHECK(xauth_send(a[0], a[1]) < 0 && errno == ELOOP);
    CHECK(xauth_send(a[0], b[1]) == 1);
    CHECK(xauth_send(b[0], a[1]) < 0 && errno == ELOOP);
    CHECK(xauth_send(b[0], fd) == 1 && !close(fd) && !close(b[1]));
    return game_ipc_live(ids, byte);
}

/* Also run inside each granted PE window, last thing before _exit.
 * Rounds 1, 2, 3 select A, B and A again. No volatile IPC is a save file. */
static int game_ipc_view(unsigned round)
{
    struct game_ipc_ids ids;
    CHECK(round >= 1 && round <= 3 && !game_ipc_empty(NULL));
    if (round < 3) CHECK(!game_ipc_seed(&ids, '0' + round));
    return 0;
}

struct game_ipc_report {
    struct game_ipc_ids ids;
    unsigned long pages, slots;
};

static int game_ipc_child(unsigned round, const struct game_ipc_ids *old, int in, int out)
{
    CHECK(dup2(in, 0) == 0 && dup2(out, 1) == 1);
    CHECK(!syscall(USHERB_ENTER_GAME) && !game_ipc_empty(old));
    struct statfs st;
    CHECK(!statfs("/dev/shm", &st));
    struct game_ipc_report report = { .pages = st.f_bfree, .slots = st.f_ffree };
    if (round < 3) CHECK(!game_ipc_seed(&report.ids, 'G'));
    CHECK(write(1, &report, sizeof report) == (ssize_t)sizeof report);
    char c;
    CHECK(read(0, &c, 1) == 1 && c == 'Q');
    if (round < 3) CHECK(!game_ipc_live(&report.ids, 'G'));
    if (round == 1) {
        kill(getpid(), SIGKILL);
        return 1;
    }
    return 0;
}

static int game_ipc_holder(void)
{
    CHECK(!syscall(USHERB_ENTER_STEAM) && !syscall(USHERB_PRIVATE_TMP));
    struct game_ipc_ids keeper;
    CHECK(!game_ipc_seed(&keeper, 'S'));
    struct game_ipc_report last = {0};
    for (unsigned round = 1; round <= 3; ++round) {
        int go[2], reply[2];
        CHECK(!pipe2(go, O_CLOEXEC) && !pipe2(reply, O_CLOEXEC));
        pid_t game = fork();
        CHECK(game >= 0);
        if (!game) _exit(game_ipc_child(round, round > 1 ? &last.ids : NULL, go[0], reply[1]));
        CHECK(!close(go[0]) && !close(reply[1]));
        struct game_ipc_report now;
        CHECK(read(reply[0], &now, sizeof now) == (ssize_t)sizeof now && !close(reply[0]));
        if (round > 1) CHECK(now.pages == last.pages && now.slots == last.slots);
        last = now;
        /* A rejected handoff cannot perform cleanup on a live game. */
        pid_t other = fork();
        CHECK(other >= 0);
        if (!other) _exit(!(syscall(USHERB_ENTER_GAME) < 0 && errno == EBUSY));
        CHECK(!profile_wait(other) && write(go[1], "Q", 1) == 1 && !close(go[1]));
        int status;
        CHECK(waitpid(game, &status, 0) == game);
        if (round == 1) CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
        else CHECK(WIFEXITED(status) && !WEXITSTATUS(status));
        CHECK(!game_ipc_live(&keeper, 'S'));
    }
    CHECK(!unlink(XA_FILE) && !unlink(GAME_TEST_SHM));
    CHECK(!unlink(GAME_TEST_FIFO) && !unlink(GAME_TEST_SOCKET));
    for (int j = 0; j < 2; ++j)
        CHECK(!shmctl(keeper.shm[j], IPC_RMID, NULL) && !semctl(keeper.sem[j], 0, IPC_RMID));
    return 0;
}

static int game_ipc_test(void)
{
    pid_t holder = fork();
    CHECK(holder >= 0);
    if (!holder) _exit(game_ipc_holder());
    CHECK(!profile_wait(holder));
    puts("Game IPC reset, live profile and retained rights OK");
    return 0;
}
