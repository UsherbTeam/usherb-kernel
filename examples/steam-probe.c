/* SPDX-License-Identifier: GPL-2.0-only */
/* Unprivileged Valve installer and restart supervisor. The guest supplies
 * no account and contains only hashes of the proprietary executables. */
#define _GNU_SOURCE
#include <archive.h>
#include <archive_entry.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "guest_network.h"
#include "steam_status.h"
#include "steam_install.h"
#include "steam_components.h"
#include "session_filter.h"
#include "../desktop.h"
#include "session_bus.h"
#include "x_authority.h"
#ifdef NATIVE_DIAGNOSTICS
#include "../tests/steam_tool_watch.h"
#endif

#define HOST "repo.steampowered.com"
#define LIMIT (64u << 20)
#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "steam-probe: %s failed (line %d, errno %d)\n", #x, __LINE__, errno); \
    ERR_print_errors_fp(stderr); exit(1); } } while (0)

struct bytes { unsigned char *p; size_t n; };

static void sha256_hex(struct bytes data, char actual[65])
{
    unsigned char hash[32];
    unsigned n;
    CHECK(EVP_Digest(data.p, data.n, hash, &n, EVP_sha256(), NULL) && n == 32);
    for (unsigned i = 0; i < n; ++i) snprintf(actual + 2*i, 3, "%02x", hash[i]);
}

static void verify(struct bytes data, size_t size, const char *digest)
{
    char actual[65];
    CHECK(data.n == size);
    sha256_hex(data, actual);
    if (strcmp(digest, actual)) {
        fputs("steam: SHA-256 mismatch. Installation stopped.\n", stderr);
        exit(US_STEAM_HASH);
    }
}

static int ready(int fd, short events)
{
    struct pollfd p = {.fd = fd, .events = events};
    int rc;
    do rc = poll(&p, 1, 30000); while (rc < 0 && errno == EINTR);
    return rc == 1;
}

static int dial(void)
{
    struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM}, *list = NULL;
    if (!guest_network_ready()) exit(US_STEAM_OFFLINE);
    int rc = getaddrinfo(HOST, "443", &hints, &list);
    if (rc) {
        fprintf(stderr, "steam: cannot resolve " HOST " (%d)\n", rc);
        exit(US_STEAM_DNS);
    }
    int fd = -1;
    for (struct addrinfo *a = list; a; a = a->ai_next) {
        fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (fd < 0) continue;
        if (!connect(fd, a->ai_addr, a->ai_addrlen)) break;
        if (errno == EINPROGRESS && ready(fd, POLLOUT)) {
            int error = 0;
            socklen_t len = sizeof error;
            if (!getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) && !error) break;
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(list);
    if (fd < 0) {
        fputs("steam: cannot connect to " HOST " on TCP 443\n", stderr);
        exit(US_STEAM_CONNECT);
    }
    return fd;
}

static void wait_tls(SSL *s, int result)
{
    int error = SSL_get_error(s, result);
    CHECK(error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE);
    CHECK(ready(SSL_get_fd(s), error == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT));
}

static struct bytes fetch(const char *path, size_t size)
{
    int fd = dial(), rc;
    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    CHECK(ctx && SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION));
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
    CHECK(SSL_CTX_load_verify_locations(ctx, "/etc/ssl/certs/ca-certificates.crt", NULL));
    SSL *s = SSL_new(ctx);
    CHECK(s && SSL_set_fd(s, fd) && SSL_set1_host(s, HOST) && SSL_set_tlsext_host_name(s, HOST));
    while ((rc = SSL_connect(s)) != 1) wait_tls(s, rc);
    CHECK(SSL_get_verify_result(s) == X509_V_OK && SSL_get0_peer_certificate(s));
    char request[2048];
    int n = snprintf(request, sizeof request,
                     "GET %s HTTP/1.0\r\nHost: " HOST "\r\nConnection: close\r\n\r\n", path);
    CHECK(n > 0 && (size_t)n < sizeof request);
    while ((rc = SSL_write(s, request, n)) <= 0) wait_tls(s, rc);
    CHECK(rc == n);
    /* Fixed-size package, no redirect, transformation or chunked transfer.
       Read exactly the signed length and verify it before any parsing. */
    struct bytes data = { malloc(size), 0 };
    CHECK(data.p);
    char header[16385] = {0};
    size_t used = 0;
    for (;;) {
        CHECK(used + 1 < sizeof header);
        rc = SSL_read(s, header + used, sizeof header - 1 - used);
        if (rc <= 0) { wait_tls(s, rc); continue; }
        used += rc;
        char *end = strstr(header, "\r\n\r\n");
        if (!end) continue;
        CHECK(!strncmp(header, "HTTP/1.1 200 ", 13) || !strncmp(header, "HTTP/1.0 200 ", 13));
        *end = 0;
        CHECK(!strcasestr(header, "\r\nTransfer-Encoding:"));
        data.n = used - (end + 4 - header);
        CHECK(data.n <= size);
        memcpy(data.p, end + 4, data.n);
        break;
    }
    while (data.n < size) {
        rc = SSL_read(s, data.p + data.n, size - data.n);
        if (rc <= 0) { wait_tls(s, rc); continue; }
        if (data.n / 4194304 != (data.n + rc) / 4194304)
            printf("Steam download %zu MiB\n", (data.n + rc) >> 20);
        data.n += rc;
    }
    SSL_shutdown(s);
    SSL_free(s);
    SSL_CTX_free(ctx);
    close(fd);
    return data;
}

/* Extract only regular members to bounded memory. No package scripts,
 * filesystem paths, symlinks, external filters or owner metadata. */
static struct bytes member(struct bytes input, const char *name)
{
    struct archive *a = archive_read_new();
    CHECK(a);
    archive_read_support_format_ar(a);
    archive_read_support_format_tar(a);
    CHECK(archive_read_support_filter_xz(a) == ARCHIVE_OK);
    CHECK(archive_read_support_filter_zstd(a) == ARCHIVE_OK);
    CHECK(archive_read_support_filter_gzip(a) == ARCHIVE_OK);
    CHECK(archive_read_open_memory(a, input.p, input.n) == ARCHIVE_OK);
    struct bytes out = {0};
    struct archive_entry *e;
    while (archive_read_next_header(a, &e) == ARCHIVE_OK) {
        const char *path = archive_entry_pathname(e);
        if (!path) continue;
        if (!strncmp(path, "./", 2)) path += 2;
        if (name ? strcmp(path, name) : (strcmp(path, "data.tar.xz") &&
            strcmp(path, "data.tar.zst") && strcmp(path, "data.tar.gz"))) continue;
        CHECK(archive_entry_filetype(e) == AE_IFREG && !archive_entry_hardlink(e));
        CHECK(archive_entry_size(e) > 0 && archive_entry_size(e) <= LIMIT);
        out.n = archive_entry_size(e);
        out.p = malloc(out.n);
        CHECK(out.p);
        CHECK(archive_read_data(a, out.p, out.n) == (ssize_t)out.n);
        break;
    }
    archive_read_free(a);
    free(input.p);
    CHECK(out.p);
    return out;
}

#define USERHOME STEAM_HOME
#define ROOT USERHOME "/.local/share/Steam"
#define CLIENT32 "ubuntu12_32/steam"
#define CLIENT64 "steamrt64/steam"
#define EXECUTABLE ROOT "/" CLIENT32
#define EXECUTABLE64 ROOT "/" CLIENT64
#define IMAGE_LIMIT (16u << 20)

static void layout(void)
{
    static const char *dirs[] = { USERHOME "/.local", USERHOME "/.local/share", ROOT,
        ROOT "/ubuntu12_32", ROOT "/logs", USERHOME "/.steam",
        USERHOME "/.cache", USERHOME "/.config" };
    for (size_t i = 0; i < sizeof dirs / sizeof *dirs; ++i) {
        struct stat st;
        CHECK(mkdir(dirs[i], 0700) == 0 || errno == EEXIST);
        CHECK(!lstat(dirs[i], &st) && S_ISDIR(st.st_mode) && st.st_uid == getuid());
    }
    const char *links[] = { USERHOME "/.steam/steam", USERHOME "/.steam/root" };
    for (size_t i = 0; i < 2; ++i) {
        /* Valve rewrites both links to the same absolute directory with
         * a trailing slash. Check the exact length and spelling, including
         * an extra byte of headroom to catch truncated, longer targets. */
        char buf[sizeof(ROOT) + 1];
        CHECK(!symlink(ROOT, links[i]) || errno == EEXIST);
        ssize_t n = readlink(links[i], buf, sizeof buf);
        CHECK((n == (ssize_t)sizeof(ROOT) - 1 ||
               (n == (ssize_t)sizeof(ROOT) && buf[sizeof(ROOT) - 1] == '/')) &&
              !memcmp(buf, ROOT, sizeof(ROOT) - 1));
    }
}

static int exists(const char *path)
{
    struct stat st;
    if (!lstat(path, &st)) return 1;
    CHECK(errno == ENOENT);
    return 0;
}

/* The updater replaces the installer and can change architectures. Accept
 * only the named, independently pinned release in its expected directory.
 * execve checks a separate immutable kernel snapshot against the allowlist. */
static int approved_client(const char *name, size_t size, const char *digest)
{
    FILE *f = fopen("/usr/share/usherb/steam.clients", "r");
    if (!f) return 0;
    char entry[64], hash[65];
    size_t bytes;
    int match = 0;
    while (fscanf(f, "%63s %zu %64s", entry, &bytes, hash) == 3)
        if (!strcmp(entry, name) && bytes == size && !strcmp(hash, digest)) {
            match = 1;
            break;
        }
    fclose(f);
    return match;
}

static size_t hash_program(const char *path, char digest[65])
{
    struct stat st;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    CHECK(fd >= 0 && !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == getuid() &&
          (st.st_mode & 0100) && st.st_size > 0 && st.st_size <= IMAGE_LIMIT);
    struct bytes data = { malloc(st.st_size), st.st_size };
    CHECK(data.p);
    for (size_t pos = 0; pos < data.n;) {
        ssize_t n = read(fd, data.p + pos, data.n - pos);
        if (n < 0 && errno == EINTR) continue;
        CHECK(n > 0);
        pos += n;
    }
    CHECK(!close(fd));
    sha256_hex(data, digest);
    free(data.p);
    return data.n;
}

/* Run the static system tool before the client can start helpers. Its
 * profile is the local Steam account, never the installing administrator.
 * Minimal audit images may omit Wine altogether. */
static void register_tool(void)
{
    char path[] = "/usr/lib/usherb/steam-pe64/proton";
    if (!exists(path)) return;
    pid_t parent = getpid(), child = fork();
    CHECK(child >= 0);
    if (!child) {
        char *args[] = {path, "--install", NULL};
        char *env[] = {"PATH=/usr/bin:/bin", NULL};
        bus_guard(parent);
        execve(path, args, env);
        _exit(126);
    }
    int status;
    pid_t rc;
    do rc = waitpid(child, &status, 0); while (rc < 0 && errno == EINTR);
    CHECK(rc == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    puts("Steam PE64 descriptor verified");
}

static int launch(char *program, int amd64, int bootstrap, char *bus_env)
{
    struct desktop_account account;
    CHECK(!desktop_account_read(&account));
    char auth_env[X_AUTH_ENV_SIZE];
    CHECK(!x_authority_environment(auth_env));
    char *args[] = {program, NULL};
    /* desktopuser dropped inherited credentials and descriptors. Keep root's
     * session environment out of the child, including loader overrides. */
    char *env[] = {
        /* desktop_prepare_launch has made /tmp private. Pressure Vessel
         * already exports /tmp, so spelling TMPDIR with its backing path
         * would ask Bubblewrap to bind the same directory inside itself. */
        "PATH=/usr/lib/usherb-runtime/bin:/usr/bin:/bin", "SHELL=/bin/bash", "HOME=" USERHOME, "TMPDIR=/tmp",
        account.user, account.logname, "LANG=en_US.UTF-8", "DISPLAY=:0", auth_env,
        /* The guest has Compose tables but no external input-method server. */
        "XMODIFIERS=@im=local",
        /* Both UTF-8 locales already ship on Desktop. Use the supported
         * pressure-vessel option instead of an extra script in Home. */
        "PRESSURE_VESSEL_GENERATE_LOCALES=0",
        "GALLIUM_DRIVER=softpipe", "LIBGL_ALWAYS_SOFTWARE=1",
        /* Pressure Vessel sets XDG_RUNTIME_DIR to /run/user/<uid>.
           Export exactly this desktop's 0700 directory into its tree. */
        "XDG_RUNTIME_DIR=" DESKTOP_RUN, "PRESSURE_VESSEL_FILESYSTEMS_RW=" DESKTOP_RUN,
        "XDG_SESSION_TYPE=x11", bus_env,
        "XDG_DATA_HOME=" USERHOME "/.local/share", "STEAMROOT=" ROOT,
        /* The first amd64 transition release shares CEF with ubuntu12_64. */
        amd64 ? "LD_LIBRARY_PATH=" ROOT "/steamrt64:" ROOT "/ubuntu12_64:/lib/x86_64-linux-gnu:/lib32" :
        bootstrap ? "LD_LIBRARY_PATH=/lib32" :
        "LD_LIBRARY_PATH=" ROOT "/ubuntu12_32:" ROOT "/ubuntu12_32/panorama:/lib32:"
            ROOT "/ubuntu12_64:/lib/x86_64-linux-gnu", NULL
    };
#ifdef NATIVE_DIAGNOSTICS
    struct steam_tool_watch tool_watch = steam_tool_watch_start(!bootstrap);
#else
    puts("Steam production launcher: private client streams");
#endif
    pid_t parent = getpid(), pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        bus_guard(parent);
#ifndef NATIVE_DIAGNOSTICS
        /* A live client may log account details or a sign-in URL. Keep
         * its text streams out of the system console and VM serial log. */
        int sink = open("/dev/null", O_RDWR);
        if (sink < 0) _exit(126);
        for (int fd = 0; fd <= 2; ++fd)
            if (dup2(sink, fd) < 0) _exit(126);
        if (sink > 2) close(sink);
#endif
        execve(program, args, env);
        perror("steam: execve");
        _exit(126);
    }
    int status;
    pid_t rc;
#ifdef NATIVE_DIAGNOSTICS
    rc = steam_tool_watch_wait(tool_watch, pid, &status);
#else
    do rc = waitpid(pid, &status, 0); while (rc < 0 && errno == EINTR);
#endif
    CHECK(rc == pid);
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) {
        fprintf(stderr, "steam: child terminated by signal %d\n", WTERMSIG(status));
        return 128 + WTERMSIG(status);
    }
    return 1;
}

static int validate_ui(const char *actual)
{
    int dir = open(ROOT "/steamrt64", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    FILE *manifest = fopen("/usr/share/usherb/steam.components", "r");
    int count = dir >= 0 && manifest ? steam_ui_check(dir, manifest, actual) : 0;
    if (manifest) fclose(manifest);
    if (dir >= 0) close(dir);
    if (!count) {
        fputs("steam: incomplete or changed UI components. Need matching Native image.\n", stderr);
        return US_STEAM_HASH;
    }
    printf("Steam UI preflight matched %d pinned components\n", count);
    return 0;
}

/* Offline and read-only with respect to the installation. Do not start
 * Valve, its updater, an X server, or create a missing client directory. */
static int verify_local(void)
{
    if (!exists(EXECUTABLE64)) {
        puts("Steam amd64 client is not installed.");
        return US_STEAM_VERSION;
    }
    char digest[65];
    size_t size = hash_program(EXECUTABLE64, digest);
    if (!approved_client(CLIENT64, size, digest)) {
        fputs("Steam client version is not approved by this image.\n", stderr);
        return US_STEAM_VERSION;
    }
    return validate_ui(digest);
}

struct steam_start {
    size_t size;
    const char *digest;
    int cached;
};

/* Valve's Linux steam.sh uses exit code 42 to request a fresh launch.
 * Do not loop on a crash or automatically replace an unknown installation. */
static int start_in_session(char *bus_env, void *arg)
{
    const struct steam_start *options = arg;
    CHECK(!chdir(ROOT));
    for (unsigned attempt = 0; attempt < 5; ++attempt) {
        int amd64 = exists(EXECUTABLE64);
        char *program = amd64 ? EXECUTABLE64 : EXECUTABLE;
        const char *name = amd64 ? CLIENT64 : CLIENT32;
        char actual[65];
        size_t bytes = hash_program(program, actual);
        int bootstrap = !amd64 && bytes == options->size && !strcmp(actual, options->digest);
        if (!bootstrap && !approved_client(name, bytes, actual)) {
            fprintf(stderr, "steam: unapproved %s (%zu bytes, SHA256 %s). "
                    "A matching Native image is required.\n", name, bytes, actual);
            return US_STEAM_VERSION;
        }
        if (amd64 && validate_ui(actual)) return US_STEAM_HASH;
        if (!attempt && options->cached)
            puts(bootstrap ? "Steam bootstrap reused from Home, SHA256 OK" :
                             "Steam updated client reused from Home, SHA256 OK");
        printf("Starting Valve %s on Usherb (%s, DISPLAY=:0)\n",
               bootstrap ? "bootstrap" : "client", name);
        int status = launch(program, amd64, bootstrap, bus_env);
        if (status != 42) return status;
        puts("Steam requested restart (42), rechecking installation");
    }
    fputs("steam: too many consecutive restarts\n", stderr);
    return 1;
}

/* A single bus spans the i386 updater and every verified restart. */
static int start(size_t size, const char *digest, int cached)
{
    struct steam_start options = {size, digest, cached};
    return session_bus_run(start_in_session, &options);
}

int main(int argc, char **argv)
{
    setbuf(stdout, NULL);
    const char *prog = strrchr(argv[0], '/');
    prog = prog ? prog + 1 : argv[0];
    int run = (argc == 1 && !strcmp(prog, "steam")) ||
              (argc == 2 && !strcmp(argv[1], "--run"));
    int local = argc == 2 && !strcmp(argv[1], "--verify");
    if (!run && !local && (argc != 2 || strcmp(argv[1], "--check"))) {
        puts("steam                        run Valve's updater and client");
        puts("steam-probe --check | --run  verify installer or start Steam");
        puts("steam-probe --verify         check the installed client and UI offline");
        return 2;
    }
    int handoff = desktop_prepare_launch();
    CHECK(handoff >= 0);
    if (handoff) {
        if (run)
            execl("/usr/bin/xsession", "xsession", "--steam", NULL);
        else
            execl("/usr/bin/desktopuser", "desktopuser", "--steam", "/usr/bin/steam-probe",
                  local ? "--verify" : "--check", NULL);
        perror("desktopuser");
        return 1;
    }
    CHECK(getuid() == DESKTOP_UID && geteuid() == DESKTOP_UID &&
          getgid() == DESKTOP_UID && getegid() == DESKTOP_UID);
    CHECK(syscall(USHERB_IS_STEAM) == 1);
    CHECK(!session_filter());
    puts("Steam unprivileged dual-ABI filter active");
    umask(0077);
    if (local) return verify_local();
    char path[1024], digest[65], elf_digest[65];
    size_t size, elf_size;
    FILE *f = fopen("/usr/share/usherb/steam.manifest", "r");
    CHECK(f && fscanf(f, "%1023s %zu %64s %zu %64s", path, &size, digest,
                      &elf_size, elf_digest) == 5);
    fclose(f);
    CHECK(!strncmp(path, "/steam/pool/", 12) && size && size <= LIMIT &&
          elf_size && elf_size <= IMAGE_LIMIT);
    puts("Steam on Usherb (UID 1000). Experimental. Do not enter credentials.");
    if (run) {
        /* Breakpad uses an absolute /tmp/dumps even with TMPDIR set.
         * Cover both direct launches and forks from the X11 session. */
        CHECK(!mkdir("/tmp/dumps", 0700) || errno == EEXIST);
        struct stat st;
        CHECK(!lstat("/tmp/dumps", &st) && S_ISDIR(st.st_mode) &&
              st.st_uid == getuid() && !(st.st_mode & 0077));
        layout();
        register_tool();
        if (exists(EXECUTABLE64) || exists(EXECUTABLE))
            return start(elf_size, elf_digest, 1);
    }
    printf("Downloading %zu bytes from https://" HOST "%s\n", size, path);
    struct bytes deb = fetch(path, size);
    verify(deb, size, digest);
    puts("Valve package SHA256 OK");
    struct bytes tar = member(deb, NULL);
    struct bytes boot = member(tar, "usr/lib/steam/bootstraplinux_ubuntu12_32.tar.xz");
    struct bytes elf = member(boot, "ubuntu12_32/steam");
    verify(elf, elf_size, elf_digest);
    int fd = memfd_create("steam", MFD_ALLOW_SEALING | MFD_CLOEXEC);
    CHECK(fd >= 0 && !ftruncate(fd, elf.n));
    for (size_t pos = 0; pos < elf.n;) {
        ssize_t n = write(fd, elf.p + pos, elf.n - pos);
        CHECK(n > 0);
        pos += n;
    }
    CHECK(!fcntl(fd, F_ADD_SEALS, F_SEAL_SEAL | F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK));
    memset(elf.p, 0, elf.n);
    CHECK(lseek(fd, 0, SEEK_SET) == 0);
    for (size_t pos = 0; pos < elf.n;) {
        ssize_t n = read(fd, elf.p + pos, elf.n - pos);
        CHECK(n > 0);
        pos += n;
    }
    verify(elf, elf_size, elf_digest);
    CHECK(!close(fd));
    puts("Steam sealed i386 ELF SHA256 OK");
    if (run) {
        if (steam_install_bootstrap(EXECUTABLE, elf.p, elf.n)) {
            perror("steam-probe: installing bootstrap without replacing existing files");
            free(elf.p);
            return 1;
        }
        free(elf.p);
        return start(elf_size, elf_digest, 0);
    }
    free(elf.p);
    return 0;
}
