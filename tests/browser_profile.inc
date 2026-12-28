/* SPDX-License-Identifier: GPL-2.0-only */
/* Exercise ProcessSingleton's profile layout within the real client
   container. These are isolated test names, never a user's browser data. */
static void probe_browser_profile(void)
{
#define PROFILE "/home/guest/.local/share/Steam/.profile-probe"
#define SHORT_DIR "/tmp/.socket-probe"
#define SOCK "/SingletonSocket"
#define COOKIE "/SingletonCookie"
    CHECK(!mkdir(PROFILE, 0700) && !mkdir(SHORT_DIR, 0700));
    CHECK(!symlink("guest-77", PROFILE "/SingletonLock"));
    const char *bad[] = {
        "/etc/passwd", "/tmp/../home/guest", "/tmp/guest/probe",
        "/tmp/.xdg-runtime/probe", "/tmp/.X11-unix/X0", "/tmp//probe",
        "/tmp/./probe", "/tmp/.socket-probe/../probe", "/run/user/0/probe"
    };
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; ++i)
        CHECK(symlink(bad[i], PROFILE SOCK) == -1 && errno == EACCES);
    CHECK(!symlink("/run/user/1000/.window-listener", PROFILE SOCK));
    CHECK(!unlink(PROFILE SOCK));
    CHECK(!symlink(SHORT_DIR SOCK, PROFILE SOCK));
    CHECK(!symlink("7766", PROFILE COOKIE) && !symlink("7766", SHORT_DIR COOKIE));
    char buf[108];
    CHECK(readlink(PROFILE SOCK, buf, sizeof buf) == sizeof(SHORT_DIR SOCK) - 1);
    CHECK(!memcmp(buf, SHORT_DIR SOCK, sizeof(SHORT_DIR SOCK) - 1));
    CHECK(readlink(SHORT_DIR COOKIE, buf, sizeof buf) == 4 && !memcmp(buf, "7766", 4));
    CHECK(readlink(PROFILE COOKIE, buf, sizeof buf) == 4 && !memcmp(buf, "7766", 4));
    CHECK(open(PROFILE SOCK, O_CREAT | O_WRONLY, 0600) == -1);
    struct sockaddr_un here = {.sun_family = AF_UNIX, .sun_path = SHORT_DIR SOCK};
    struct sockaddr_un alias = {.sun_family = AF_UNIX, .sun_path = PROFILE SOCK};
    int listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    int client = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(listener >= 0 && client >= 0);
    CHECK(!bind(listener, (struct sockaddr *)&here, sizeof here) && !listen(listener, 5));
    CHECK(!connect(client, (struct sockaddr *)&alias, sizeof alias));
    int peer = accept(listener, NULL, NULL);
    CHECK(peer >= 0 && write(client, "42", 2) == 2 && read(peer, buf, 2) == 2);
    CHECK(!memcmp(buf, "42", 2) && !close(peer) && !close(client) && !close(listener));
    CHECK(!unlink(SHORT_DIR SOCK) && !unlink(SHORT_DIR COOKIE) && !rmdir(SHORT_DIR));
    CHECK(!unlink(PROFILE SOCK) && !unlink(PROFILE COOKIE));
    CHECK(!unlink(PROFILE "/SingletonLock") && !rmdir(PROFILE));
    static const char ok[] = "SteamRT profile lock, cookies and session socket OK\n";
    CHECK(write(1, ok, sizeof ok - 1) > 0);
#undef COOKIE
#undef SOCK
#undef SHORT_DIR
#undef PROFILE
}
