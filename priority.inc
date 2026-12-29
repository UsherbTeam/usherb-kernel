/* SPDX-License-Identifier: GPL-2.0-only */
/* getpriority(2) addresses a thread, not its leader, on Linux. Keep
   this small state out of the assembly-visible struct task. Nice 0
   leaves round-robin scheduling and the cold boot path unchanged. */
struct slice { signed char nice; unsigned char credit, extended; };
static struct slice slices[SLOTS];

int process_nice(unsigned slot) { return slices[slot].nice; }

static long priority_call(int set, int which, int who, int value)
{
    if ((unsigned)which > 2) return -22;
    if (who < 0) return -3;
    int caller = process_uid();
    if (which == 0) who = who ? who : process_local_pid(current.pid);
    if (which == 1) {
        who = who ? process_global_pid(who) : runtime_pgid();
        if (who < 0) return -3;
    }
    if (which == 2) {
        if (!who) who = caller;
        else if (credentials[active].ns) {
            if (!process_id_matches(who, 0)) return -3;
            who = caller;
        }
    }
    if (value > 19) value = 19;
    if (value < -20) value = -20;
    int best = 0, error = 0;
    for (unsigned i = 0; i < task_end; ++i) {
        if (!live(i) || (caller && !process_peer(i) && process_uid_at(i) == caller)) continue;
        int tid = pid_view(pid_ns[active], i);
        if (!tid || (!which && tid != who) ||
            (which == 1 && runtime_group(tasks[i].leader, 0) != who) ||
            (which == 2 && process_uid_at(i) != who)) continue;
        int nice = slices[i].nice;
        if (best < 20 - nice) best = 20 - nice;
        if (!set) continue;
        /* Namespace-local privileges never increase the host task's share. */
        if (caller && process_uid_at(i) != caller) error = -1;
        else if (value < nice && caller) error = -13;
        else if (value != nice) slices[i] = (struct slice){ .nice = value };
    }
    if (!best) return -3;
    return set ? error : best; /* kernel ABI 1..40, libc translates to nice */
}

/* Weight 20-nice. A runnable background thread gets one quantum per
   20 credits. Never defer a pending fatal signal or an I/O wakeup. */
static int postpone(unsigned i)
{
    struct slice *s = &slices[i];
    if (s->nice <= 0 || tasks[i].state != RUN ||
        tasks[tasks[i].leader].fatal || tasks[tasks[i].leader].stopped) return 0;
    s->credit += 20 - s->nice;
    if (s->credit < 20) return 1;
    s->credit -= 20;
    return 0;
}

/* Root may select a weight up to 40. An extra tick must not earn
   another bonus, so only charge every normal slice. */
static int extend_quantum(void)
{
    struct slice *s = &slices[active];
    if (s->nice >= 0 || current.state != RUN || owner.stopped || owner.fatal) return 0;
    if (s->extended) {
        s->extended = 0;
        return 0;
    }
    s->credit -= s->nice;
    if (s->credit < 20) return 0;
    s->credit -= 20;
    s->extended = 1;
    return 1;
}
