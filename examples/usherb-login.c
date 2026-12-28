/* SPDX-License-Identifier: GPL-2.0-only */
/* Single-seat installer and local authentication for Usherb Native.
 * The system disk contains a one-use marker, never default credentials. */
#define _GNU_SOURCE
#include <crypt.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <termios.h>
#include <unistd.h>
#include "../desktop.h"

#define SETUP "!Usherb-Setup-v1!\n"
#define SHADOW "/etc/shadow"
#define TAIL ":0:0:99999:7:::\n"
enum { LOGIN_MAX = 24, PASS_MAX = 64, HASH_LEN = 60 };
static char user[LOGIN_MAX + 1], hashes[2][HASH_LEN + 1];
static struct crypt_data work;

static _Noreturn void stopped(const char *msg)
{
    fprintf(stderr, "\nSetup/login stopped. %s\n", msg);
    _exit(111);
}

static void load(const char *path, char *out, size_t size)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) stopped("Check the installed system disk.");
    ssize_t n = read(fd, out, size);
    if (n <= 0 || (size_t)n == size || memchr(out, 0, n) || close(fd))
        stopped("Cannot read the account database.");
    out[n] = 0;
}

static void save(const char *path, const char *text, int shadow)
{
    int flags = O_WRONLY | O_CLOEXEC | O_NOFOLLOW;
    /* Shadow goes from the shorter marker to the full records in one
       filesystem write. Empty or damaged records never enable enrollment. */
    int fd = open(path, flags | (shadow ? 0 : O_CREAT | O_TRUNC), shadow ? 0600 : 0644);
    if (fd < 0 || write(fd, text, strlen(text)) != (ssize_t)strlen(text) || close(fd))
        stopped("Cannot save the account database.");
    char check[512];
    load(path, check, sizeof check);
    if (strcmp(check, text)) stopped("Account data did not persist.");
    explicit_bzero(check, sizeof check);
}

static int line(const char *prompt, char *out, size_t size, int hidden)
{
    struct termios old, t;
    if (hidden) {
        if (tcgetattr(0, &old)) stopped("No secure console.");
        t = old;
        t.c_lflag &= ~ECHO;
        if (tcsetattr(0, TCSANOW, &t) || tcgetattr(0, &t) || (t.c_lflag & ECHO))
            stopped("Cannot disable console echo.");
    }
    fputs(prompt, stdout);
    char input[1024];
    ssize_t n;
    do n = read(0, input, sizeof input); while (n < 0 && errno == EINTR);
    if (hidden && tcsetattr(0, TCSANOW, &old)) stopped("Cannot restore console.");
    if (n <= 0) stopped("Console closed.");
    int ok = (size_t)n <= size && input[n - 1] == '\n';
    if (ok) memcpy(out, input, n - 1);
    out[ok ? n - 1 : 0] = 0;
    explicit_bzero(input, sizeof input);
    return ok;
}

static int valid_name(const char *name)
{
    if (*name < 'a' || *name > 'z' || strlen(name) > LOGIN_MAX ||
        !strcmp(name, "root") || !strcmp(name, "nobody")) return 0;
    return name[strspn(name, "abcdefghijklmnopqrstuvwxyz0123456789_-")] == 0;
}

static void entropy(unsigned char bytes[16])
{
    if (getrandom(bytes, 16, 0) != 16) stopped("Random source unavailable.");
}

static int matches(const char *password, const char *hash)
{
    char *result = crypt_r(password, hash, &work);
    int ok = result && strlen(result) == HASH_LEN && !strcmp(result, hash);
    explicit_bzero(&work, sizeof work);
    return ok;
}

static void enroll(int root)
{
    char a[PASS_MAX + 1] = {0}, b[PASS_MAX + 1] = {0};
    for (;;) {
        int ok = line(root ? "New root password: " : "New user password: ", a, sizeof a, 1);
        ok &= line("Repeat password: ", b, sizeof b, 1);
        if (ok && strlen(a) >= 8 && !strcmp(a, b) && (!root || !matches(a, hashes[0]))) break;
        explicit_bzero(a, sizeof a);
        explicit_bzero(b, sizeof b);
        puts("Use 8-64 characters, matching entries and separate passwords.");
    }
    explicit_bzero(b, sizeof b);
    unsigned char random[16];
    entropy(random);
    char salt[CRYPT_GENSALT_OUTPUT_SIZE];
    if (!crypt_gensalt_rn("$2b$", 10, (char *)random, sizeof random, salt, sizeof salt))
        stopped("Password hashing unavailable.");
    char *hash = crypt_r(a, salt, &work);
    explicit_bzero(a, sizeof a);
    if (!hash || strlen(hash) != HASH_LEN || strncmp(hash, "$2b$10$", 7))
        stopped("Cannot generate password hash.");
    memcpy(hashes[root], hash, HASH_LEN + 1);
    explicit_bzero(&work, sizeof work);
}

static void records(int install)
{
    char data[512], disk[512];
    snprintf(data, sizeof data, "root:x:0:0:root:/home/desktop:/bin/bash\n"
             "%s:x:1000:1000:Desktop:" DESKTOP_HOME ":/bin/bash\n", user);
    if (install) save("/etc/passwd", data, 0);
    load("/etc/passwd", disk, sizeof disk);
    if (strcmp(data, disk)) stopped("Incorrect account names on the system disk.");
    snprintf(data, sizeof data, "root:x:0:\n%s:x:1000:\n", user);
    if (install) save("/etc/group", data, 0);
    load("/etc/group", disk, sizeof disk);
    if (strcmp(data, disk)) stopped("Incorrect groups on the system disk.");
    load("/etc/machine-id", disk, sizeof disk);
    if (strlen(disk) != 33 || strspn(disk, "0123456789abcdef") != 32 ||
        disk[32] != '\n' || strspn(disk, "0") == 32)
        stopped("Invalid machine ID on the system disk.");
}

static void setup(void)
{
    puts("\n  Usherb Native   |   System installation\n"
         "  1/3  Create a local user\n"
         "  Start with a-z. Use up to 24 letters, digits, '-' or '_'.");
    while (!line("Username: ", user, sizeof user, 0) || !valid_name(user))
        puts("Invalid or reserved name.");
    puts("  2/3  Passwords (8-64 characters, US keyboard, input hidden)");
    enroll(0);
    enroll(1);
    printf("  3/3  Install accounts %s (UID 1000) and root\n", user);
    char answer[16];
    if (!line("Type INSTALL to save: ", answer, sizeof answer, 0) || strcmp(answer, "INSTALL"))
        stopped("Cancelled before writing credentials.");
    unsigned char id[16];
    entropy(id);
    id[6] = (id[6] & 15) | 64;
    id[8] = (id[8] & 63) | 128;
    char data[512];
    for (int i = 0; i < 16; ++i) snprintf(data + 2*i, 3, "%02x", id[i]);
    strcpy(data + 32, "\n");
    save("/etc/machine-id", data, 0);
    records(1);
    snprintf(data, sizeof data, "root:%s" TAIL "%s:%s" TAIL, hashes[1], user, hashes[0]);
    save(SHADOW, data, 1);
    explicit_bzero(data, sizeof data);
#ifdef USHERB_ENROLL_ONLY
    puts("Account setup confirmed.");
#else
    puts("Installation complete. Sign in to Usherb.");
#endif
}

static void accounts(void)
{
    char db[512];
    load(SHADOW, db, sizeof db);
    if (!strcmp(db, SETUP)) { setup(); load(SHADOW, db, sizeof db); }
    char *p = db;
    for (int root = 1; root >= 0; --root) {
        char *name = strsep(&p, ":");
        if (!p || (root ? strcmp(name, "root") : !valid_name(name)))
            stopped("Invalid account record.");
        if (!root) strcpy(user, name);
        if (strncmp(p, "$2b$10$", 7) || strlen(p) < HASH_LEN ||
            strspn(p+7, "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz") != HASH_LEN-7 ||
            strncmp(p + HASH_LEN, TAIL, strlen(TAIL)))
            stopped("Damaged account record.");
        memcpy(hashes[root], p, HASH_LEN);
        p += HASH_LEN + strlen(TAIL);
    }
    if (*p) stopped("Unexpected account data.");
    explicit_bzero(db, sizeof db);
}

int main(void)
{
    if (getuid() || geteuid()) return 1;
    setbuf(stdout, NULL);
    accounts();
    records(0);
#ifdef USHERB_ENROLL_ONLY
    explicit_bzero(hashes, sizeof hashes);
    return 0;
#else
    int root = 0;
    for (;;) {
        char name[LOGIN_MAX + 1], pass[PASS_MAX + 1] = {0};
        int ok = line("usherb login: ", name, sizeof name, 0);
        root = !strcmp(name, "root");
        ok &= line("Password: ", pass, sizeof pass, 1);
        ok &= matches(pass, hashes[root]);
        explicit_bzero(pass, sizeof pass);
        if (ok && (root || !strcmp(name, user))) break;
        puts("Login incorrect.");
        sleep(2);
    }
    explicit_bzero(hashes, sizeof hashes);
    if (!root) {
        if (syscall(USHERB_ENTER_CONSOLE) || getuid() != DESKTOP_UID || geteuid() != DESKTOP_UID)
            stopped("Cannot start user session. Check the Home disk.");
        char prompt[64];
        snprintf(prompt, sizeof prompt, "%s@usherb:\\w$ ", user);
        if (setenv("HOME", DESKTOP_HOME, 1) || setenv("TMPDIR", DESKTOP_TMP, 1) ||
            setenv("USER", user, 1) || setenv("LOGNAME", user, 1) ||
            setenv("XDG_RUNTIME_DIR", DESKTOP_TMP, 1) ||
            setenv("XDG_CONFIG_HOME", DESKTOP_HOME "/.config", 1) ||
            setenv("XDG_CACHE_HOME", DESKTOP_HOME "/.cache", 1) ||
            setenv("PS1", prompt, 1) || chdir(DESKTOP_HOME))
            stopped("Cannot initialize the user environment.");
    }
    /* Keep a single authenticated session bus across user applications. */
    if (!root) {
        execl("/usr/bin/desktopbus", "desktopbus", "--", "/bin/bash",
              "--noprofile", "--norc", "--noediting", "-i", (char *)NULL);
        stopped("Cannot start the user session bus.");
    }
    execl("/bin/bash", "bash", "--noprofile", "--norc", "--noediting", "-i", (char *)NULL);
    stopped("Cannot start GNU Bash.");
#endif
}
