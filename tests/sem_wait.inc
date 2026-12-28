/* SPDX-License-Identifier: GPL-2.0-only */
/* Native and i386 share the six-byte sembuf layout. Test a compound
   operation changing which semaphore blocks it, including a sibling
   modifying the original list while the operation sleeps. */
static void expect_waiters(int id, int index, int op, int expected)
{
    for (int i = 0; i < 100; ++i) {
        int count = semctl(id, index, op);
        CHECK(count >= 0);
        if (count == expected) return;
        usleep(1000);
    }
    CHECK(semctl(id, index, op) == expected);
}

static void sem_waiters(void)
{
    int id = semget(IPC_PRIVATE, 2, 0600);
    CHECK(id >= 0 && !semctl(id, 1, SETVAL, 1));
    struct sembuf *ops = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                              MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(ops != MAP_FAILED);
    ops[0] = (struct sembuf){0, -1, 0};
    ops[1] = (struct sembuf){1, 0, 0};
    int status;
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) _exit(semop(id, ops, 2) != 0);
    expect_waiters(id, 0, GETNCNT, 1);
    CHECK(!semctl(id, 1, GETZCNT) && !semctl(id, 0, GETZCNT));
    ops[0].sem_op = -3; /* kernel retains the submitted operations */
    CHECK(!semctl(id, 0, SETVAL, 1));
    expect_waiters(id, 1, GETZCNT, 1);
    CHECK(!semctl(id, 0, GETNCNT) && semctl(id, 0, GETVAL) == 1);
    CHECK(!semctl(id, 1, SETVAL, 0));
    CHECK(waitpid(pid, &status, 0) == pid && !status);
    CHECK(!semctl(id, 1, GETZCNT) && !semctl(id, 0, GETVAL));
    CHECK(semctl(id, 2, GETNCNT) == -1 && errno == EINVAL);
    ops[0].sem_flg = IPC_NOWAIT;
    CHECK(semop(id, ops, 1) == -1 && errno == EAGAIN && !semctl(id, 0, GETNCNT));
    ops[0].sem_flg = 0;
    pid = fork();
    CHECK(pid >= 0);
    if (!pid) _exit(semop(id, ops, 1) != -1 || errno != EIDRM);
    expect_waiters(id, 0, GETNCNT, 1);
    CHECK(!semctl(id, 0, IPC_RMID));
    int fresh = semget(IPC_PRIVATE, 2, 0600);
    CHECK(fresh >= 0 && fresh != id && !semctl(fresh, 0, GETNCNT));
    CHECK(waitpid(pid, &status, 0) == pid && !status);
    CHECK(!semctl(fresh, 0, IPC_RMID) && !munmap(ops, 4096));
    int no_read = semget(IPC_PRIVATE, 1, 0200);
    CHECK(no_read >= 0 && semctl(no_read, 0, GETZCNT) == -1 && errno == EACCES);
    CHECK(!semctl(no_read, 0, IPC_RMID));
    puts("guest semaphore wait counts, snapshot and removal OK");
}
