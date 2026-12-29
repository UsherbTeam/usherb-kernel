/* SPDX-License-Identifier: GPL-2.0-only */
/* Yaherb DE (yde): a small desktop on /dev/fb0 and evdev. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "../vmmouse.h"
#include "yde_gfx.h"
#include "ushell2_wall.h"
#include "linuxapps.h"

enum { TERM, FILES, EDIT, ABOUT, LOCAL_APPS, APPS = LOCAL_APPS + LINUX_APPS };
enum { ACT_NONE, ACT_WINDOWS, ACT_PLOT, ACT_QT, ACT_EXIT, ACT_FORWARDED };
enum { MENU_CLOSED, MENU_MAIN, MENU_QT, MENU_LINUX };

struct win { int open, x, y, w, h; };
static struct win win[APPS] = {
    { 0, 40, 60, 704, 432 }, { 0, 150, 90, 486, 420 },
    { 0, 220, 130, 540, 380 }, { 0, 230, 190, 400, 210 }
};
static int order[APPS];
static int mx, my, drag = -1, dx, dy;
static int menu, sel, russian, shift, ctrl;
static int u2, u2_desk, u2_home[APPS], u2_ring, u2_bell = 1;

static int visible_window(int id)
{
    return win[id].open && (!u2 || u2_home[id] == u2_desk);
}
static char clock_text[6], about[4][64];
static const wchar_t *const names[LOCAL_APPS] = { L"Терминал", L"Файлы", L"Редактор", L"О системе" };

/* Linux clients share YDE's stacking order but have independent lifetimes.
 * A hidden client retains its session until explicitly closed. */
enum { YDE_STOPPED, YDE_CONNECTED, YDE_DISCONNECTED };
static struct {
    int state, installed;
    char error[128];
} guest[LINUX_APPS];
#ifdef NATIVE_DESKTOP
static long play_presented;
static int play_online;
static int steam_on_canvas;
#endif

static int top_win(void);
static void raise_win(int id);
static void release_input(void);
static void refresh_linux(void);
static void linux_menu(void);
static void u2_open(int scope);
static void switch_theme(void);
static int open_linux(int i);

/* ---------- UTF-8 ---------- */
static int encode(wchar_t c, char *o)
{
    if (c < 0x80) { o[0] = c; return 1; }
    if (c < 0x800) { o[0] = 0xc0 | c >> 6; o[1] = 0x80 | (c & 63); return 2; }
    o[0] = 0xe0 | c >> 12; o[1] = 0x80 | (c >> 6 & 63); o[2] = 0x80 | (c & 63);
    return 3;
}

/* Returns bytes used; invalid input becomes '?'. */
static int decode(const char *s, int n, wchar_t *c)
{
    unsigned char a = s[0];
    int len = a < 0x80 ? 1 : (a & 0xe0) == 0xc0 ? 2 : (a & 0xf0) == 0xe0 ? 3 :
              (a & 0xf8) == 0xf0 ? 4 : 1;
    *c = len == 1 ? (a < 0x80 ? a : '?') : a & (0x7f >> len);
    if (len > n) { *c = '?'; return 1; }
    for (int i = 1; i < len; ++i) {
        if ((s[i] & 0xc0) != 0x80) { *c = '?'; return 1; }
        *c = *c << 6 | (s[i] & 63);
    }
    return len;
}

static void utf(int x, int y, const char *s, int cols, uint32_t color, int bold)
{
    int n = strlen(s);
    for (int i = 0; i < n && cols > 0; --cols) {
        wchar_t c;
        i += decode(s + i, n - i, &c);
        x += letter(x, y, c, color, bold);
    }
}

/* ---------- terminal: a real Bash behind pipes ---------- */
enum { LINES = 300, COLS = 76, ROWS = 17, HIST = 16, INPUT = 200 };
static wchar_t scroll[LINES][COLS + 1];
static int lines = 1, col, back, busy, escape, marking, marklen;
static char mark[512], cwd[512] = "/root", partial[4];
static int npartial;
static wchar_t input[INPUT + 1], history[HIST][INPUT + 1];
static int ilen, nhist, hpos;
static pid_t shell_pid = -1;
static int cmd_fd = -1, in_fd = -1, out_fd = -1;

static void newline(void)
{
    if (lines == LINES)
        memmove(scroll, scroll + 1, sizeof scroll - sizeof scroll[0]);
    else
        ++lines;
    wmemset(scroll[lines - 1], 0, COLS + 1);
    col = 0;
}

static void emit(wchar_t c)
{
    if (escape) {                       /* drop ANSI colour and cursor codes */
        if (escape == 1) escape = c == '[' ? 2 : 0;
        else if (c >= 0x40 && c <= 0x7e) escape = 0;
        return;
    }
    if (marking) {                      /* \036 cwd \037: command finished */
        if (c == 0x1f) {
            mark[marklen] = 0;
            strcpy(cwd, mark);
            marking = busy = 0;
            if (col) newline();
        } else if (marklen + 4 < (int)sizeof mark) marklen += encode(c, mark + marklen);
        return;
    }
    if (c == 7 && u2 && u2_bell) u2_ring = 1;
    else if (c == 27) escape = 1;
    else if (c == '\n') newline();
    else if (c == '\r') col = 0;
    else if (c == '\b') { if (col) --col; }
    else if (c == '\t') do emit(' '); while (col % 8);
    else if (c == '\f') { lines = 1; col = 0; wmemset(scroll[0], 0, COLS + 1); }
    else if (c >= 32) {
        if (col == COLS) newline();
        scroll[lines - 1][col++] = c;
    }
}

static void feed(const char *s, int n)
{
    for (int i = 0; i < n; ++i) {
        /* A command may end with a partial UTF-8 or terminal escape.
           Its completion marker must still release the prompt. */
        if (s[i] == 0x1e) {
            escape = npartial = marklen = 0;
            marking = 1;
            continue;
        }
        partial[npartial++] = s[i];
        unsigned char a = partial[0];
        int need = a < 0xc0 ? 1 : a < 0xe0 ? 2 : a < 0xf0 ? 3 : 4;
        if (npartial < need) continue;
        wchar_t c;
        decode(partial, npartial, &c);
        npartial = 0;
        emit(c);
    }
}

static void say(const char *s) { feed(s, strlen(s)); }

static void term_stop(void)
{
    if (shell_pid > 0) {
        if (kill(-shell_pid, SIGKILL)) kill(shell_pid, SIGKILL);
        while (waitpid(shell_pid, NULL, 0) < 0 && errno == EINTR) {}
        close(cmd_fd); close(in_fd); close(out_fd);
    }
    shell_pid = -1;
    cmd_fd = in_fd = out_fd = -1;
    busy = marking = escape = npartial = 0;
}

static void term_start(void)
{
    int c[2], in[2], out[2];
    if (shell_pid > 0) return;
    if (pipe2(c, O_CLOEXEC)) goto fail;
    if (pipe2(in, O_CLOEXEC)) { close(c[0]); close(c[1]); goto fail; }
    if (pipe2(out, O_CLOEXEC)) {
        close(c[0]); close(c[1]); close(in[0]); close(in[1]);
        goto fail;
    }
    shell_pid = fork();
    if (!shell_pid) {
        if (setpgid(0, 0) < 0) _exit(126);
        if (chdir(cwd)) perror(cwd);   /* keep the directory across restarts */
        /* Move aside first so that fd 3 is not overwritten too early. */
        int a = fcntl(c[0], F_DUPFD, 10), b = fcntl(in[0], F_DUPFD, 10);
        int d = fcntl(out[1], F_DUPFD, 10);
        if (a < 0 || b < 0 || d < 0 || dup2(a, 3) < 0 || dup2(b, 0) < 0 ||
            dup2(d, 1) < 0 || dup2(d, 2) < 0) _exit(126);
        close(a); close(b); close(d);
        setenv("TERM", "dumb", 1);
        execl("/bin/bash", "bash", "--noprofile", "--norc", "-c",
              "while IFS= read -r -u 3 l; do eval \"$l\"; printf '\\036%s\\037' \"$PWD\"; done",
              (char *)NULL);
        perror("/bin/bash");
        _exit(127);
    }
    close(c[0]); close(in[0]); close(out[1]);
    if (shell_pid < 0) { close(c[1]); close(in[1]); close(out[0]); goto fail; }
    /* Close the race with a Ctrl+C arriving before the child is scheduled.
       After exec the child has already set its group and EACCES is harmless. */
    setpgid(shell_pid, shell_pid);
    cmd_fd = c[1]; in_fd = in[1]; out_fd = out[0];
    if (fcntl(out_fd, F_SETFL, O_NONBLOCK) < 0 ||
        fcntl(in_fd, F_SETFL, O_NONBLOCK) < 0 ||
        fcntl(cmd_fd, F_SETFL, O_NONBLOCK) < 0) {
        term_stop();
        goto fail;
    }
    return;
fail:
    say("yde: не удалось запустить Bash\n");
}

static void term_read(void)
{
    char b[512];
    ssize_t n = 0;
    for (int i = 0; i < 16 && (n = read(out_fd, b, sizeof b)) > 0; ++i) feed(b, n);
    if (!n) {
        term_stop();
        say("\n[Bash завершён, Enter запустит заново]\n");
    }
}

/* The package catalog exposes regular, read-only markers. A marker never
 * supplies a command line. Both launch paths verify the executable itself. */
#define QT_BIN "/usr/bin/"
#define QT_SUFFIX ".qtapp"
enum { QT_NAME = 24, QT_LIMIT = 384 }; /* at most 768 catalog files, two per app */
static char qt_apps[QT_LIMIT][QT_NAME + 1];
#ifdef NATIVE_DESKTOP
_Static_assert((int)LINUX_NAME >= (int)QT_NAME, "desktop slot must fit a Qt application name");
#else
static char qt_path[sizeof QT_BIN + QT_NAME];
#endif
static int qt_count, qt_error;

static int qt_name(const char *s)
{
    size_t n = strlen(s);
    if (!n || n > QT_NAME) return 0;
    for (size_t i = 0; i < n; ++i) {
        char c = s[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || (i && strchr("._+-", c))) continue;
        return 0;
    }
    return 1;
}

static int qt_available(const char *name)
{
    if (!qt_name(name)) return 0;
    struct stat marker, program;
    char path[sizeof QT_BIN + QT_NAME + sizeof QT_SUFFIX];
    snprintf(path, sizeof path, QT_BIN "%.*s" QT_SUFFIX, QT_NAME, name);
    if (lstat(path, &marker) || !S_ISREG(marker.st_mode) || marker.st_size != 7 ||
        !(marker.st_mode & 0444) || (marker.st_mode & 0333))
        return 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    char tag[7];
    ssize_t n = read(fd, tag, sizeof tag);
    close(fd);
    if (n != 7 || (memcmp(tag, "qt5-wl\n", 7) && memcmp(tag, "qt6-wl\n", 7))) return 0;
    path[sizeof QT_BIN - 1 + strlen(name)] = 0;
    return !lstat(path, &program) && S_ISREG(program.st_mode) &&
           program.st_dev == marker.st_dev && (program.st_mode & 0111) && !access(path, X_OK);
}

static int qt_compare(const void *a, const void *b) { return strcmp(a, b); }

static void qt_menu(void)
{
    menu = MENU_QT;
    sel = qt_count = qt_error = 0;
    DIR *dir = opendir(QT_BIN);
    if (!dir) { qt_error = 1; return; }
    while (qt_count < QT_LIMIT) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) { qt_error = errno; break; }
        size_t n = strlen(entry->d_name);
        if (n <= sizeof QT_SUFFIX - 1) continue;
        n -= sizeof QT_SUFFIX - 1;
        if (n > QT_NAME || strcmp(entry->d_name + n, QT_SUFFIX)) continue;
        char *name = qt_apps[qt_count];
        memcpy(name, entry->d_name, n);
        name[n] = 0;
        if (qt_available(name)) ++qt_count;
    }
    closedir(dir);
    qsort(qt_apps, qt_count, sizeof qt_apps[0], qt_compare);
}

static void app_open(int id);

static void launch_error(const char *message)
{
    back = 0;
    app_open(TERM);
    if (col) newline();
    say(message);
    say("\n");
}

static int qt_request(const char *name)
{
    if (!qt_name(name)) {
        launch_error("Использование: qt <имя>  Например: qt qtclock");
    } else if (!qt_available(name)) {
        launch_error("Приложение Qt недоступно. Проверьте список в меню F1.");
    } else {
#ifdef NATIVE_DESKTOP
        /* A rescan may reorder qt_apps. Keep the running application's
         * name in its window slot until it has actually been reaped. */
        int slot = -1;
        for (int i = LINUX_BUILTINS; i < LINUX_APPS; ++i) {
            if (!strcmp(linux_names[i], name)) return open_linux(i);
            if (slot < 0 && guest[i].state == YDE_STOPPED) slot = i;
        }
        if (slot < 0) launch_error("Нет свободных окон. Закройте одно из приложений.");
        else {
            strcpy(linux_names[slot], name);
            return open_linux(slot);
        }
#else
        snprintf(qt_path, sizeof qt_path, QT_BIN "%.*s", QT_NAME, name);
        return ACT_QT;
#endif
    }
    return ACT_NONE;
}

static int term_submit(void)
{
    char line[INPUT * 3 + 2];
    int n = 0;
    for (int i = 0; i < ilen; ++i) n += encode(input[i], line + n);
    line[n] = 0;
    term_start();
    back = 0;
    if (!busy) {
        if (col) newline();
        say(cwd); say(" $ "); say(line); say("\n");
        if (ilen) {
            if (nhist == HIST) memmove(history, history + 1, sizeof history - sizeof history[0]);
            else ++nhist;
            wcscpy(history[nhist - 1], input);
        }
        hpos = nhist;
    } else { say(line); say("\n"); }
    /* Intercept the YDE shortcut before forwarding ordinary input to Bash.
     * A running terminal program still receives all of its own stdin. */
    int action = ACT_NONE;
    char *command = line + strspn(line, " \t");
    size_t verb = strcspn(command, " \t");
    int remote = verb == 5 && !strncmp(command, "linux", 5);
    /* Bare theme commands change this session. Keep Bash syntax,
       arguments and the input to an active program intact. */
    int single = !command[verb + strspn(command+verb, " \t")];
#ifdef NATIVE_DESKTOP
    int desktop_app = single && *command ? linux_find(command) : -1;
#endif
    if (!busy && single && ((verb == 6 && !strncmp(command, "ushell", 6)) ||
                            (verb == 7 && !strncmp(command, "ushell2", 7)))) {
        if (u2 != (verb == 7)) switch_theme();
        if (u2) u2_desk = u2_home[TERM];
#ifdef NATIVE_DESKTOP
    } else if (!busy && desktop_app >= 0 && (desktop_app < NATIVE_PLOT ||
                desktop_app == NATIVE_SVGA || desktop_app == NATIVE_GAME ||
                desktop_app == NATIVE_SHIFT || desktop_app == NATIVE_SHIFT_RT ||
                desktop_app == NATIVE_BEACON)) {
        action = open_linux(desktop_app);
    } else if (!busy && single && qt_available(command)) {
        action = qt_request(command);
#endif
    } else if (!busy && (remote || (verb == 2 && !strncmp(command, "qt", 2)))) {
        char *name = command + verb;
        name += strspn(name, " \t");
        size_t len = strlen(name);
        while (len && (name[len-1] == ' ' || name[len-1] == '\t')) name[--len] = 0;
        if (remote && len) {
            refresh_linux();
            int i = linux_find(name);
#ifdef NATIVE_DESKTOP
            /* The terminal shortcut can open the catalog but cannot
             * accept an offer the user has not seen. */
            if (i == NATIVE_PLAY) linux_menu();
            else
#endif
            if (i >= 0 && (i < LINUX_BUILTINS || guest[i].installed)) action = open_linux(i);
            else launch_error("Неизвестное приложение. Нажмите F3 для выбора.");
        } else if (remote) linux_menu();
        else if (!len && u2) u2_open(MENU_QT);
        else if (!len) qt_menu();
        else action = qt_request(name);
    } else if (!busy && !strcmp(line, "clear")) emit('\f');
    else if (shell_pid > 0) {
        line[n++] = '\n';
        if (write(busy ? in_fd : cmd_fd, line, n) != n) say("yde: ввод не отправлен\n");
        else busy = 1;
    }
    ilen = 0; input[0] = 0;
    return action;
}

static int term_key(unsigned code)
{
    if (ctrl && code == KEY_C) {
        term_stop(); say("^C\n"); term_start(); ilen = 0; input[0] = 0;
    } else if (ctrl && code == KEY_L) emit('\f');
    else if (code == KEY_ENTER) return term_submit();
    else if (code == KEY_PAGEUP) back = back + ROWS / 2 > lines - 1 ? lines - 1 : back + ROWS / 2;
    else if (code == KEY_PAGEDOWN) back = back > ROWS / 2 ? back - ROWS / 2 : 0;
    else if (code == KEY_BACKSPACE) { if (ilen) input[--ilen] = 0; }
    else if (code == KEY_UP || code == KEY_DOWN) {
        if (code == KEY_UP && hpos) --hpos;
        else if (code == KEY_DOWN && hpos < nhist) ++hpos;
        wcscpy(input, hpos < nhist ? history[hpos] : L"");
        ilen = wcslen(input);
    } else {
        wchar_t c = ctrl ? 0 : typed(code, russian, shift);
        if (c && ilen < INPUT) { input[ilen++] = c; input[ilen] = 0; back = 0; }
    }
    return ACT_NONE;
}

/* ---------- files ---------- */
enum { ENTRIES = 128, VISIBLE = 13, LIMIT = 1024 };
struct entry { char name[256]; int dir; };
static struct entry entries[ENTRIES];
static int nent, fsel, ftop, naming, confirm_delete;
static char dir[512] = "/root";
static wchar_t name[65];
static int nname;
static char status[128];

static void join(char *out, size_t size, const char *a, const char *b)
{
    snprintf(out, size, "%s%s%s", a, strcmp(a, "/") ? "/" : "", b);
}

static int by_name(const void *a, const void *b)
{
    const struct entry *x = a, *y = b;
    return x->dir != y->dir ? y->dir - x->dir : strcmp(x->name, y->name);
}

static void list(void)
{
    DIR *d = opendir(dir);
    nent = fsel = ftop = confirm_delete = 0;
    if (!d) { snprintf(status, sizeof status, "Не открыть: %s", strerror(errno)); return; }
    struct dirent *e;
    while (nent < ENTRIES && (e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char path[800];
        struct stat st;
        join(path, sizeof path, dir, e->d_name);
        snprintf(entries[nent].name, 256, "%s", e->d_name);
        entries[nent++].dir = !stat(path, &st) && S_ISDIR(st.st_mode);
    }
    closedir(d);
    qsort(entries, nent, sizeof entries[0], by_name);
}

static void go_up(void)
{
    char *s = strrchr(dir, '/');
    if (s == dir) s[1] = 0; else if (s) *s = 0;
    status[0] = 0;
    list();
}

/* ---------- editor ---------- */
static wchar_t doc[LIMIT + 1];
static int dlen, cur, dirty, discard;
static char file[800], note[96];

static int doc_bytes(void)
{
    char b[4];
    int n = 0;
    for (int i = 0; i < dlen; ++i) n += encode(doc[i], b);
    return n;
}

/* A discard confirmation is valid only while the same warning is visible.
 * Editing, a failed save or returning to work all require a new warning. */
static void cancel_discard(void)
{
    if (discard) {
        discard = 0;
        note[0] = 0;
    }
}

static void raise_win(int id)
{
    if (id != EDIT) cancel_discard();
#ifdef NATIVE_DESKTOP
    if (id >= LOCAL_APPS) native[id - LOCAL_APPS].pending_close = 0;
#endif
    if (top_win() != id) release_input();
    if (u2 && win[id].open) u2_desk = u2_home[id];
    else u2_home[id] = u2 ? u2_desk : 0;
    int i = 0;
    while (order[i] != id) ++i;
    for (; i < APPS - 1; ++i) order[i] = order[i + 1];
    order[APPS - 1] = id;
    win[id].open = 1;
}

/* Refuses files it could not write back unchanged. */
static void edit_open(const char *path)
{
    if (dirty && strcmp(path, file)) {
        raise_win(EDIT);
        snprintf(note, sizeof note, "Сначала сохраните (Ctrl+S)");
        return;
    }
    if (dirty) { raise_win(EDIT); return; }
    char b[LIMIT + 1];
    struct stat st;
    if (stat(path, &st) || !S_ISREG(st.st_mode)) {
        snprintf(status, sizeof status, "Это не обычный файл");
        return;
    }
    int fd = open(path, O_RDONLY), n = 0;
    ssize_t r = 0;
    while (fd >= 0 && n <= LIMIT && (r = read(fd, b + n, LIMIT + 1 - n)) > 0) n += r;
    if (fd >= 0) close(fd);
    if (fd < 0 || r < 0 || n > LIMIT || memchr(b, 0, n)) {
        snprintf(status, sizeof status, "Только текст до %d байт", LIMIT);
        return;
    }
    dlen = 0;
    for (int i = 0; i < n; ) {
        wchar_t c;
        int used = decode(b + i, n - i, &c);
        char check[4];
        if (c > 0xffff || encode(c, check) != used || memcmp(check, b + i, used)) {
            snprintf(status, sizeof status, "Неподдерживаемая кодировка");
            dlen = 0; file[0] = 0;
            return;
        }
        doc[dlen++] = c;
        i += used;
    }
    snprintf(file, sizeof file, "%s", path);
    cur = dlen; dirty = discard = 0; note[0] = 0;
    raise_win(EDIT);
}

static void edit_save(void)
{
    char b[LIMIT * 3];
    int n = 0;
    if (!file[0]) { snprintf(note, sizeof note, "Создайте файл в окне «Файлы»"); return; }
    for (int i = 0; i < dlen; ++i) n += encode(doc[i], b + n);
    if (n > LIMIT) { snprintf(note, sizeof note, "Слишком большой: %d из %d байт", n, LIMIT); return; }
    int fd = open(file, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    int ok = fd >= 0 && write(fd, b, n) == n;
    int error = errno;
    if (fd >= 0 && close(fd)) ok = 0, error = errno;
    if (ok) { dirty = discard = 0; snprintf(note, sizeof note, "Сохранено"); }
    else snprintf(note, sizeof note, "Ошибка: %s", strerror(error));
}

static void insert(wchar_t c)
{
    char b[4];
    if (doc_bytes() + encode(c, b) > LIMIT) {
        snprintf(note, sizeof note, "Предел файла %d байт", LIMIT);
        return;
    }
    wmemmove(doc + cur + 1, doc + cur, dlen - cur);
    doc[cur++] = c; ++dlen; dirty = 1; note[0] = 0;
}

static int line_start(int i) { while (i && doc[i - 1] != '\n') --i; return i; }
static int line_end(int i) { while (i < dlen && doc[i] != '\n') ++i; return i; }

static void edit_key(unsigned code)
{
    cancel_discard();
    if (ctrl) { if (code == KEY_S) edit_save(); return; }
    if (!file[0]) return;
    int start = line_start(cur), column = cur - start;
    if (code == KEY_LEFT) { if (cur) --cur; }
    else if (code == KEY_RIGHT) { if (cur < dlen) ++cur; }
    else if (code == KEY_HOME) cur = start;
    else if (code == KEY_END) cur = line_end(cur);
    else if (code == KEY_UP && start) {
        int p = line_start(start - 1);
        cur = p + column < start - 1 ? p + column : start - 1;
    } else if (code == KEY_DOWN && line_end(cur) < dlen) {
        int n = line_end(cur) + 1, e = line_end(n);
        cur = n + column < e ? n + column : e;
    } else if (code == KEY_BACKSPACE && cur) {
        wmemmove(doc + cur - 1, doc + cur, dlen - cur);
        --cur; --dlen; dirty = 1;
    } else if (code == KEY_DELETE && cur < dlen) {
        wmemmove(doc + cur, doc + cur + 1, dlen - cur - 1);
        --dlen; dirty = 1;
    } else if (code == KEY_ENTER) insert('\n');
    else {
        wchar_t c = typed(code, russian, shift);
        if (c) insert(c);
    }
}

static void start_naming(int kind)
{
    naming = kind; nname = 0; name[0] = 0; confirm_delete = 0; status[0] = 0;
}

static void create(void)
{
    char n[200], path[800];
    int len = 0;
    for (int i = 0; i < nname; ++i) len += encode(name[i], n + len);
    n[len] = 0;
    if (!len || strchr(n, '/') || !strcmp(n, ".") || !strcmp(n, "..")) {
        snprintf(status, sizeof status, "Недопустимое имя");
        return;
    }
    join(path, sizeof path, dir, n);
    int rc;
    if (naming == 2) rc = mkdir(path, 0755);
    else {
        int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
        rc = fd < 0 ? -1 : close(fd);
    }
    if (rc) { snprintf(status, sizeof status, "Не создано: %s", strerror(errno)); return; }
    int was_file = naming == 1;
    naming = 0;
    list();
    snprintf(status, sizeof status, "Создано");
    if (was_file) edit_open(path);
}

static void remove_selected(void)
{
    if (!nent) return;
    if (entries[fsel].dir) { snprintf(status, sizeof status, "Папки ядро пока не удаляет"); return; }
    if (!confirm_delete) {
        confirm_delete = 1;
        snprintf(status, sizeof status, "Удалить? Нажмите ещё раз");
        return;
    }
    char path[800];
    join(path, sizeof path, dir, entries[fsel].name);
    if (!strcmp(path, file) && dirty) {
        confirm_delete = 0;
        snprintf(status, sizeof status, "Файл открыт и не сохранён");
    } else if (unlink(path)) {
        confirm_delete = 0;
        snprintf(status, sizeof status, "Не удалено: %s", strerror(errno));
    } else {
        if (!strcmp(path, file)) file[0] = 0, dlen = cur = 0;
        list();
        snprintf(status, sizeof status, "Удалено");
    }
}

static void open_selected(void)
{
    if (!nent) return;
    char path[800];
    join(path, sizeof path, dir, entries[fsel].name);
    if (entries[fsel].dir) {
        if (strlen(path) >= sizeof dir) return;
        strcpy(dir, path);
        status[0] = 0;
        list();
    } else edit_open(path);
}

static void select_entry(int i)
{
    fsel = i < 0 ? 0 : i >= nent ? (nent ? nent - 1 : 0) : i;
    if (fsel < ftop) ftop = fsel;
    if (fsel >= ftop + VISIBLE) ftop = fsel - VISIBLE + 1;
    confirm_delete = 0;
    status[0] = 0;
}

static void files_key(unsigned code)
{
    if (naming) {
        if (code == KEY_ENTER) create();
        else if (code == KEY_BACKSPACE) { if (nname) name[--nname] = 0; }
        else {
            wchar_t c = typed(code, russian, shift);
            if (c && nname < 40) name[nname++] = c, name[nname] = 0;
        }
    } else if (ctrl && code == KEY_N) start_naming(shift ? 2 : 1);
    else if (code == KEY_UP) select_entry(fsel - 1);
    else if (code == KEY_DOWN) select_entry(fsel + 1);
    else if (code == KEY_ENTER) open_selected();
    else if (code == KEY_BACKSPACE) go_up();
    else if (code == KEY_DELETE) remove_selected();
}

/* ---------- desktop ---------- */
static const struct { unsigned icon; const wchar_t *label; } items[] = {
    { 0xf120, L"Терминал" }, { 0xf07b, L"Файлы" }, { 0xf044, L"Редактор" },
    { 0xf05a, L"О системе" }, { 0xf2d2, L"Окна Wayland" }, { 0xf201, L"График Qt" },
    { 0xf067, L"Приложения Qt" }, { 0xf011, L"Выйти в консоль" },
    { 0xf2d2, L"Linux-приложения" }
};
enum { ITEMS = COUNT(items), QT_ITEM = 6, LINUX_ITEM = 8,
       MENU_W = 300, ROW = 44, MENU_H = ITEMS * ROW + 16,
       QT_ROWS = 5, LINUX_ROWS = 6 };
static int menu_x, menu_y;

#include "ushell2.h"
#include "ushell2_icons.h"

static void ui_init(void)
{
    mx = W / 2;
    my = H / 2;
    menu_x = (W - MENU_W) / 2;
    menu_y = 120 + (H - 600) / 2;
    for (int i = 0; i < APPS; ++i) order[i] = i;

    /* Spread the first windows across opposite corners of the work area. */
    static const int grid[][2] = {
        {0,0}, {2,2}, {1,1}, {2,0}, {0,2}, {1,0}, {1,2}, {0,1}, {2,1}
    };
    int width = APP_WIDTH + 2, height = APP_HEIGHT + TITLE + 2;
    for (int i = 0; i < LINUX_APPS; ++i) {
        const int *cell = grid[i % COUNT(grid)];
        int x = 18 + (W - width - 36) * cell[0] / 2;
        int y = 48 + (H - height - 64) * cell[1] / 2;
        win[LOCAL_APPS+i] = (struct win){ 0, x, y, width, height };
    }
    u2_alternate = (struct win){ 0, (W-U2_WIDTH)/2, (H-U2_HEIGHT)/2+6,
                                 U2_WIDTH, U2_HEIGHT };
}

static void wallpaper(void)
{
    if (u2) {
        ushell2_wall(wall, W, H);
        return;
    }
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            uint32_t c = mix(0x151826, 0x0b0c12, y * 255 / H);
            int ex = (x - 620) / 2, ey = (y - 90) / 2, d = ex * ex + ey * ey;
            if (d < 40000) c = mix(c, 0x3b3f8f, (40000 - d) / 320);
            ex = (x - 130) / 2; ey = (y - 560) / 2; d = ex * ex + ey * ey;
            if (d < 30000) c = mix(c, 0x1f6f78, (30000 - d) / 300);
            wall[y * W + x] = c;
        }
}

static int top_win(void)
{
    for (int i = APPS - 1; i >= 0; --i)
        if (visible_window(order[i])) return order[i];
    return -1;
}

static void draw_term(const struct win *w, int focused)
{
    int x = w->x + 10, y = w->y + TITLE + 8;
    box(w->x + 2, w->y + TITLE + 2, w->w - 4, w->h - TITLE - 4, 10, 0x10111a, 255);
    int end = lines - back, first = end > ROWS ? end - ROWS : 0;
    for (int i = first; i < end; ++i, y += 20) text(x, y, scroll[i], TEXT, 0);
    /* prompt or program input on its own row */
    y = w->y + w->h - 28;
    box(w->x + 8, y - 6, w->w - 16, 1, 0, 0x2a2d3b, 255);
    int n = strlen(cwd), used = 0;
    if (!busy) {
        const char *tail = n > 30 ? cwd + n - 30 : cwd;
        while ((*tail & 0xc0) == 0x80) ++tail;
        utf(x, y, tail, 30, ACCENT, 1);
        for (int i = 0; tail[i]; ++i) used += (tail[i] & 0xc0) != 0x80;
    }
    x += used * CELL;
    x += letter(x, y, busy ? 0x2026 : '$', MUTED, 1) + CELL;
    int room = (w->x + w->w - 14 - x) / CELL;
    const wchar_t *s = input + (ilen > room ? ilen - room : 0);
    while (*s) x += letter(x, y, *s++, TEXT, 0);
    if (focused) box(x + 1, y + 2, 2, 16, 0, ACCENT, 255);
}

static void button(int x, int y, int wide, unsigned icon, const wchar_t *label)
{
    box(x, y, wide, 28, 8, 0xffffff, 20);
    letter(x + 6, y + 4, icon, ACCENT, 0);
    text(x + 28, y + 4, label, TEXT, 0);
}

/* x offsets and widths of the four toolbar buttons */
static const int bx[] = { 12, 114, 232, 330 }, bw[] = { 96, 112, 92, 110 };

static void draw_files(const struct win *w)
{
    int x = w->x, y = w->y + TITLE + 8;
    button(x + bx[0], y, bw[0], 0xf067, L"Файл");
    button(x + bx[1], y, bw[1], 0xf07b, L"Папка");
    button(x + bx[2], y, bw[2], 0xf062, L"Вверх");
    button(x + bx[3], y, bw[3], 0xf1f8, L"Удалить");
    int n = strlen(dir);
    const char *tail = n > 50 ? dir + n - 50 : dir;
    while ((*tail & 0xc0) == 0x80) ++tail;
    utf(x + 16, y + 36, tail, 50, MUTED, 0);
    y += 62;
    for (int i = ftop; i < nent && i < ftop + VISIBLE; ++i, y += 21) {
        if (i == fsel) box(x + 8, y, w->w - 16, 21, 6, ACCENT, 56);
        letter(x + 16, y, entries[i].dir ? 0xf07b : 0xf15b, entries[i].dir ? ACCENT : MUTED, 0);
        utf(x + 42, y, entries[i].name, 46, TEXT, 0);
    }
    y = w->y + w->h - 28;
    if (naming) {
        const wchar_t *label = naming == 2 ? L"Имя папки: " : L"Имя файла: ";
        text(x + 16, y, label, ACCENT, 1);
        int nx = x + 16 + wcslen(label) * CELL;
        text(nx, y, name, TEXT, 0);
        box(nx + nname * CELL + 1, y + 2, 2, 16, 0, ACCENT, 255);
    } else utf(x + 16, y, status, 50, MUTED, 0);
}

/* Lay out the document; returns the cursor's visual row. */
static int layout(const struct win *w, int top, int draw, int focused)
{
    int cols = (w->w - 36) / CELL, rows = (w->h - TITLE - 46) / 20;
    int row = 0, c = 0, crow = 0;
    for (int i = 0; i <= dlen; ++i) {
        if (i < dlen && doc[i] != '\n' && c == cols) ++row, c = 0;
        int x = w->x + 18 + c * CELL, y = w->y + TITLE + 10 + (row - top) * 20;
        int visible = draw && row >= top && row < top + rows;
        if (i == cur) {
            crow = row;
            if (visible && focused) box(x, y + 2, 2, 16, 0, ACCENT, 255);
        }
        if (i == dlen) break;
        if (doc[i] == '\n') ++row, c = 0;
        else { if (visible) letter(x, y, doc[i], TEXT, 0); ++c; }
    }
    return crow;
}

static void draw_edit(const struct win *w, int focused)
{
    int rows = (w->h - TITLE - 46) / 20;
    if (!file[0]) {
        text(w->x + 18, w->y + TITLE + 14, L"Откройте или создайте файл в «Файлах»", MUTED, 0);
        return;
    }
    int crow = layout(w, 0, 0, 0);
    layout(w, crow >= rows ? crow - rows + 1 : 0, 1, focused);
    char s[64];
    int y = w->y + w->h - 26;
    box(w->x + 8, y - 6, w->w - 16, 1, 0, 0x2a2d3b, 255);
    snprintf(s, sizeof s, "%d/%d байт%s", doc_bytes(), LIMIT, dirty ? " · изменён" : "");
    utf(w->x + 16, y, s, 28, MUTED, 0);
    if (note[0]) utf(w->x + 260, y, note, 29, ACCENT, 0);
    else text(w->x + w->w - 16 - 16 * CELL, y, L"Ctrl+S сохранить", MUTED, 0);
}

/* ---------- Linux application windows ---------- */
static void connection_lost(int i)
{
    const char *why = linux_status(i);
    snprintf(guest[i].error, sizeof guest[i].error, "%s",
             why ? why : "Connection lost. Open the application again to retry.");
    guest[i].state = YDE_DISCONNECTED;
    linux_close(i);
}

static int open_linux(int i)
{
    int id = LOCAL_APPS + i;
#ifdef NATIVE_DESKTOP
    if (i == NATIVE_PLAY && guest[i].state != YDE_CONNECTED &&
        (!play_valid_ticket(play_presented) || play_presented != play_preview)) {
        launch_error("Откройте F3 и проверьте игру перед запуском.");
        return ACT_NONE;
    }
    if (native[i].withdrawn) {
        launch_error("Приложение ещё завершает работу.");
        return ACT_NONE;
    }
#endif
    if (guest[i].state != YDE_CONNECTED) {
        if (!linux_installed(i)) {
#ifdef NATIVE_DESKTOP
            if (i == NATIVE_PLAY)
                launch_error("Нет ожидающей игры. Повторите запуск в Steam.");
            else if (i == NATIVE_SHIFT_RT)
                launch_error("Сначала обновите Steam. Для игры без Steam выберите shift-lane.");
            else launch_error("Нет приложения на диске Desktop.");
#else
            char hint[128];
            snprintf(hint, sizeof hint, "Для установки введите: pacman -S %.*s", LINUX_NAME, linux_names[i]);
            launch_error(hint);
#endif
            return ACT_NONE;
        }
#ifdef NATIVE_DESKTOP
        /* Center the first window. Leave title bars reachable when cascading. */
        static const int offsets[][2] = {{0,0},{72,16},{-72,-16},{0,-24}};
        int n = 0;
        for (int j = 0; j < LINUX_APPS; ++j)
            n += visible_window(LOCAL_APPS+j) && guest[j].state == YDE_CONNECTED;
        const int *offset = offsets[n % COUNT(offsets)];
        win[id].x = (W - win[id].w) / 2 + offset[0];
        win[id].y = (H - APP_HEIGHT) / 2 - 1 + offset[1];
#endif
        if (linux_open(i) < 0) connection_lost(i);
        else guest[i].state = YDE_CONNECTED;
    }
    raise_win(id);
    return ACT_NONE;
}

static void hide_window(int id, int close_session)
{
    if (id == EDIT) cancel_discard();
    release_input();
#ifdef NATIVE_DESKTOP
    if (id >= LOCAL_APPS && close_session && guest[id-LOCAL_APPS].state == YDE_CONNECTED) {
        native_request_close(id-LOCAL_APPS);
        return;
    }
#endif
    win[id].open = 0;
    if (id >= LOCAL_APPS && close_session) {
        int i = id - LOCAL_APPS;
        if (guest[i].state == YDE_CONNECTED) linux_close(i);
        guest[i].state = YDE_STOPPED;
    }
}

#ifdef NATIVE_DESKTOP
/* Menu logout closes clients in front-to-back order. A modal dialog
 * stays interactive, even on a different workspace. If the user responds
 * or resumes working, further logouts require another explicit request. */
static int logout_window = -1;
static int close_next_window(void)
{
    for (int j = APPS - 1; j >= 0; --j) {
        int id = order[j];
        if (id < LOCAL_APPS || guest[id-LOCAL_APPS].state != YDE_CONNECTED ||
            native[id-LOCAL_APPS].withdrawn) continue;
        raise_win(id);
        hide_window(id, 1);
        logout_window = id;
        return 1;
    }
    return 0;
}

/* Positive values identify the only damaged window. -1 requests full
 * composition after an exit, a menu change or multiple updates. */
static int update_linux(int *visible)
{
    int dirty_id = 0;
    *visible = 0;
    for (int i = 0; i < LINUX_APPS; ++i) {
        if (guest[i].state != YDE_CONNECTED) continue;
        int id = LOCAL_APPS + i;
        int showing = visible_window(id);
        int changed = linux_tick(i);
        if (changed == 2 || changed < 0) {
            if (top_win() == id) release_input();
            if (changed < 0) connection_lost(i);
            else {
                win[id].open = 0;
                guest[i].state = YDE_STOPPED;
                linux_close(i);
            }
            dirty_id = -1;
        } else if (changed == NATIVE_VISIBILITY) {
            /* Keep this slot, the input pipe, mapping and PID until waitpid.
             * A nested dialog during cleanup must remain interactive. */
            if (native[i].withdrawn) {
                if (top_win() == id) release_input();
                win[id].open = 0;
            } else {
                logout_window = -1;
                raise_win(id);
            }
            dirty_id = -1;
        } else if (showing) {
            *visible = 1;
            if (changed) dirty_id = dirty_id ? -1 : id;
        }
    }
    return dirty_id;
}

static void native_row(uint32_t *dst, const uint32_t *src, int row)
{
    if (APP_WIDTH == DESKTOP_W)
        memcpy(dst, src + row * DESKTOP_W, DESKTOP_W * sizeof *dst);
    else {
        src += row * 5 / 4 * DESKTOP_W;
        for (int j = 0; j < APP_WIDTH; ++j) dst[j] = src[j * 5 / 4];
    }
}
#else
/* One visible connection per pass, round robin. Never read or poll hidden
 * clients here. Input handling gets a turn between updates. */
static int update_linux(int *visible)
{
    static int next;
    *visible = 0;
    for (int n = 0; n < LINUX_APPS; ++n) {
        int i = next;
        next = (next + 1) % LINUX_APPS;
        if (!visible_window(LOCAL_APPS+i) || guest[i].state != YDE_CONNECTED) continue;
        *visible = 1;
        int changed = linux_tick(i);
        if (changed < 0) {
            connection_lost(i);
            if (top_win() == LOCAL_APPS+i) release_input();
        }
        return changed != 0;
    }
    return 0;
}
#endif

static void draw_linux(int i, int focused)
{
    const struct win *w = &win[LOCAL_APPS+i];
    int x = w->x, y = w->y;
    uint32_t edge = focused ? 0x4a5175 : 0x2a2d3b;
    /* Draw the decoration separately. Do not shade or blend client pixels. */
    box(x, y, w->w, TITLE + 12, 12, edge, 255);
    box(x+1, y+1, w->w-2, TITLE + 12, 11, PANEL, 255);
    if (u2) u2_app_icon(x+15, y+8, 20, MENU_LINUX, LOCAL_APPS+i, focused);
    else letter(x+16, y+8, 0xf2d2, focused ? ACCENT : MUTED, 0);
    utf(x+44, y+8, linux_names[i], 32, focused ? TEXT : MUTED, 1);
#ifdef NATIVE_DESKTOP
    if (i == NATIVE_PLAY && native[i].appid) {
        char label[24];
        snprintf(label, sizeof label, "AppID %u", native[i].appid);
        utf(x+152, y+8, label, 16, focused ? 0xf0c685 : MUTED, 0);
    }
    /* Keep this warning in the shell decoration, outside Valve's pixels. */
    if (i == NATIVE_STEAM)
        utf(x+118, y+8, "Тест. Не вводите пароль и не сканируйте QR", (w->w-188)/CELL,
            focused ? 0xf0c685 : MUTED, 0);
#endif
    box(x+w->w-62, y+17, 12, 3, 0, focused ? TEXT : MUTED, 255);
    box(x+w->w-28, y+12, 12, 12, 6, focused ? 0xff6b81 : 0x4a4d5e, 255);
    box(x, y+TITLE, w->w, 1, 0, edge, 255);
    box(x, y+w->h-1, w->w, 1, 0, edge, 255);

    x++;
    y += TITLE + 1;
    const char *status = guest[i].state == YDE_CONNECTED ? linux_status(i) : guest[i].error;
    const uint32_t *pixels = status ? NULL : linux_pixels(i);
#ifdef NATIVE_DESKTOP
    if (pixels && i == NATIVE_STEAM) steam_on_canvas = 1;
#endif
    for (int row = 0; row < APP_HEIGHT; ++row) {
        uint32_t *dst = pix + (y + row)*W + x;
        dst[-1] = dst[APP_WIDTH] = edge;
#ifdef NATIVE_DESKTOP
        if (pixels) native_row(dst, pixels, row);
#else
        if (pixels) memcpy(dst, pixels + row*APP_WIDTH, APP_WIDTH * sizeof *dst);
#endif
        else for (int j = 0; j < APP_WIDTH; ++j) dst[j] = PANEL;
    }
    if (!pixels) {
        if (!status) status = "Waiting for the first frame...";
        utf(x+18, y+20, status, (APP_WIDTH-36)/CELL, TEXT, 0);
        if (guest[i].state == YDE_DISCONNECTED)
            text(x+18, y+50, L"Нажмите F3 и откройте приложение снова.", MUTED, 0);
    }
}

static void draw_window(int id, int focused)
{
    if (u2 && id == TERM) {
        u2_terminal(&win[id], focused);
        return;
    }
    if (id >= LOCAL_APPS) {
        draw_linux(id - LOCAL_APPS, focused);
        return;
    }
    const struct win *w = &win[id];
    shadow(w->x, w->y, w->w, w->h);
    box(w->x - 1, w->y - 1, w->w + 2, w->h + 2, 13, focused ? 0x4a5175 : 0x2a2d3b, 255);
    box(w->x, w->y, w->w, w->h, 12, PANEL, 255);
    text(w->x + 18, w->y + 8, names[id], focused ? TEXT : MUTED, 1);
    if (id == EDIT && file[0]) utf(w->x + 110, w->y + 8, strrchr(file, '/') + 1, 40, MUTED, 0);
    box(w->x + w->w - 28, w->y + 12, 12, 12, 6, focused ? 0xff6b81 : 0x4a4d5e, 255);
    box(w->x + 1, w->y + TITLE, w->w - 2, 1, 0, 0x2a2d3b, 255);
    if (id == TERM) draw_term(w, focused);
    else if (id == FILES) draw_files(w);
    else if (id == EDIT) draw_edit(w, focused);
    else
        for (int i = 0; i < 4; ++i)
            utf(w->x + 22, w->y + TITLE + 18 + i * 34, about[i], 40, i ? TEXT : ACCENT, !i);
}

static int qt_first(void) { return sel / QT_ROWS * QT_ROWS; }

static void draw_qt_menu(void)
{
    int x = menu_x + 20;
    letter(x, menu_y + 18, items[QT_ITEM].icon, ACCENT, 0);
    text(x + 30, menu_y + 18, items[QT_ITEM].label, TEXT, 1);
    if (!qt_count) {
        text(x, menu_y + 78, qt_error ? L"Ошибка чтения /usr/bin" : L"Приложений пока нет", TEXT, 0);
        text(x, menu_y + 124, L"В терминале YDE введите:", MUTED, 0);
        text(x, menu_y + 154, L"pacman -S qtclock qtcalc", ACCENT, 0);
        button(x, menu_y + 218, 234, 0xf120, L"Enter — в терминал");
    } else {
        for (int j = 0; j < QT_ROWS && qt_first() + j < qt_count; ++j) {
            int i = qt_first() + j, y = menu_y + 8 + (j + 1) * ROW;
            if (i == sel) box(menu_x + 8, y, MENU_W - 16, ROW - 4, 10, ACCENT, 56);
            letter(x, y + 10, 0xf15b, i == sel ? ACCENT : MUTED, 0);
            utf(x + 30, y + 10, qt_apps[i], QT_NAME, TEXT, 0);
        }
        text(x, menu_y + 282, L"В терминале: qt <имя>", MUTED, 0);
        if (qt_count > QT_ROWS) {
            char page[32];
            snprintf(page, sizeof page, "Ещё  %d/%d", sel/QT_ROWS + 1,
                     (qt_count + QT_ROWS - 1)/QT_ROWS);
            box(menu_x + 166, menu_y + 316, 116, 28, 8, 0xffffff, 20);
            utf(menu_x + 176, menu_y + 320, page, 11, TEXT, 0);
        }
    }
    text(x, menu_y + 320, L"Esc — назад", MUTED, 0);
}

/* Only menu positions are compacted. Window, input and transport state use
 * stable slots, including while a running application is minimized. */
static int linux_ids[LINUX_APPS], linux_count;

static void refresh_linux(void)
{
#ifdef NATIVE_DESKTOP
    /* Capture the offer once for both the label and the eventual claim.
     * A redraw or keypress must not retarget an already visible card. */
    long ticket = syscall(USHERB_PLAY_PREVIEW);
    long net = play_valid_ticket(ticket) ? syscall(USHERB_PLAY_NETWORK, ticket) : -1;
    play_preview = net == 0 || net == 1 ? ticket : 0;
    play_online = net == 1;
    play_presented = 0;
#endif
    for (int i = 0; i < LINUX_APPS; ++i) {
        guest[i].installed = guest[i].state == YDE_CONNECTED || linux_installed(i);
        if (i >= LINUX_BUILTINS && !guest[i].installed && !win[LOCAL_APPS+i].open) {
            linux_names[i][0] = 0;
            guest[i].state = YDE_STOPPED;
        }
    }

#ifdef NATIVE_DESKTOP
    linux_count = NATIVE_PLOT;
    for (int i = 0; i < linux_count; ++i) linux_ids[i] = i;
    linux_ids[linux_count++] = NATIVE_SHIFT;
    if (guest[NATIVE_SHIFT_RT].installed) linux_ids[linux_count++] = NATIVE_SHIFT_RT;
    linux_ids[linux_count++] = NATIVE_SVGA;
    linux_ids[linux_count++] = NATIVE_GAME;
    if (guest[NATIVE_BEACON].installed) linux_ids[linux_count++] = NATIVE_BEACON;
    /* Consumption removes the entry. A running game remains on the Windows tab. */
    if (guest[NATIVE_PLAY].state != YDE_CONNECTED && guest[NATIVE_PLAY].installed)
        linux_ids[linux_count++] = NATIVE_PLAY;
#else
    DIR *dir = opendir("/usr/bin");
    if (dir) {
        int slot = LINUX_BUILTINS;
        struct dirent *entry;
        while ((entry = readdir(dir))) {
            while (slot < LINUX_APPS && linux_names[slot][0]) ++slot;
            if (slot == LINUX_APPS) break;
            char name[LINUX_NAME + 1];
            if (!linux_marker_name(entry->d_name, name) || linux_find(name) >= 0) continue;
            strcpy(linux_names[slot], name);
            if (linux_installed(slot)) guest[slot].installed = 1;
            else linux_names[slot][0] = 0;
        }
        closedir(dir);
    }

    linux_count = 0;
    for (int i = 0; i < LINUX_APPS; ++i)
        if (i < LINUX_BUILTINS || guest[i].installed) linux_ids[linux_count++] = i;
#endif
}

static void linux_menu(void)
{
    if (u2) { u2_open(MENU_LINUX); return; }
    release_input();
    menu = MENU_LINUX;
    sel = 0;
    refresh_linux();
}

static int linux_first(void) { return sel / LINUX_ROWS * LINUX_ROWS; }

static void draw_linux_menu(void)
{
    int x = menu_x + 20;
    letter(x, menu_y + 18, items[LINUX_ITEM].icon, ACCENT, 0);
    text(x + 30, menu_y + 18, items[LINUX_ITEM].label, TEXT, 1);
    int first = linux_first();
    int selected = linux_ids[sel];
    for (int j = 0; j < LINUX_ROWS && first+j < linux_count; ++j) {
        int i = linux_ids[first+j], y = menu_y + 8 + (j + 1) * ROW;
        if (i == selected) box(menu_x + 8, y, MENU_W - 16, ROW - 4, 10, ACCENT, 56);
        letter(x, y+10, 0xf2d2, i == selected ? ACCENT : MUTED, 0);
        utf(x+30, y+10, linux_names[i], LINUX_NAME, TEXT, 0);
#ifdef NATIVE_DESKTOP
        if (i == NATIVE_PLAY) {
            play_presented = play_preview;
            unsigned app = (uint32_t)play_preview;
            if (app) {
                char label[24];
                snprintf(label, sizeof label, "AppID %u", app);
                utf(x+129, y+10, label, 16, 0xf0c685, 0);
                continue;
            }
        }
#endif
        int wide = strlen(linux_names[i]) > 16;
        const wchar_t *label = !guest[i].installed ? L"Нет" :
            guest[i].state != YDE_CONNECTED ? L"Запуск" :
#ifdef NATIVE_DESKTOP
            native[i].withdrawn ? L"Закрытие" :
#endif
            win[LOCAL_APPS+i].open ? (wide ? L"Окно" : L"Открыто") : L"Скрыто";
        text(x + (wide ? 218 : 184), y+10, label, guest[i].installed ? ACCENT : MUTED, 0);
    }
    char hint[64];
#ifdef NATIVE_DESKTOP
    if (selected == NATIVE_PLAY)
        snprintf(hint, sizeof hint, "Enter — игра %s", play_online ? "с сетью" : "без сети");
    else
#endif
    snprintf(hint, sizeof hint, "%s %.*s",
             guest[selected].installed ? "linux" : "pacman -S", LINUX_NAME, linux_names[selected]);
    utf(x, menu_y+322, hint, 28, ACCENT, 0);
    text(x, menu_y+364, L"Esc — назад", MUTED, 0);
    if (linux_count > LINUX_ROWS) {
        char page[32];
        snprintf(page, sizeof page, "Ещё  %d/%d", sel/LINUX_ROWS + 1,
                 (linux_count + LINUX_ROWS - 1)/LINUX_ROWS);
        box(menu_x + 166, menu_y + 360, 116, 28, 8, 0xffffff, 20);
        utf(menu_x + 176, menu_y + 364, page, 11, TEXT, 0);
    }
}

#include "ushell2_launcher.h"

static void ui_draw(void)
{
    memcpy(pix, wall, (size_t)W * H * sizeof *pix);
    int top = top_win();
    if (!u2 && top < 0 && !menu) text((W - 21 * CELL) / 2, H - 48, L"F1 — меню приложений", MUTED, 0);
    for (int i = 0; i < APPS; ++i)
        if (visible_window(order[i])) draw_window(order[i], order[i] == top && !menu);
    if (u2) u2_panel();
    else {
        box(0, 0, W, BAR, 0, 0x0d0e15, 215);
        if (menu) box(8, 5, 92, 24, 8, 0xffffff, 28);
        box(18, 12, 10, 10, 3, ACCENT, 255);
        text(36, 7, L"Yaherb", TEXT, 1);
        utf(W / 2 - 22, 7, clock_text, 5, TEXT, 1);
        box(W - 52, 6, 40, 22, 7, 0xffffff, 24);
        text(W - 41, 7, russian ? L"RU" : L"EN", TEXT, 1);
    }
    if (menu && u2) { u2_draw_menu(); return; }
    if (menu) {
        int bar = BAR;
        box(0, bar, W, H-bar, 0, 0, 90);
        int h = menu == MENU_QT ? MENU_H - ROW : MENU_H;
        shadow(menu_x, menu_y, MENU_W, h);
        box(menu_x, menu_y, MENU_W, h, 14, PANEL, menu == MENU_MAIN ? 250 : 255);
        if (menu == MENU_QT) draw_qt_menu();
        else if (menu == MENU_LINUX) draw_linux_menu();
        else for (int i = 0; i < ITEMS; ++i) {
            int y = menu_y + 8 + i * ROW;
            if (i == sel) box(menu_x + 8, y, MENU_W - 16, ROW - 4, 10, ACCENT, 56);
            letter(menu_x + 20, y + 10, items[i].icon, i == sel ? ACCENT : MUTED, 0);
            text(menu_x + 50, y + 10, items[i].label, TEXT, 0);
        }
    }
}

static void app_open(int id)
{
    raise_win(id);
    if (id == TERM) term_start();
    if (id == FILES) list();
}

/* Change only the appearance and geometry. No shell is restarted and
 * the editor, guest applications and their stacking order are preserved. */
static void switch_theme(void)
{
    cancel_discard();
    release_input();
    menu = MENU_CLOSED;
    struct win old = win[TERM];
    win[TERM] = u2_alternate;
    win[TERM].open = old.open;
    u2_alternate = old;
    u2 = !u2;
    u2_next = 0;
    wallpaper();
    if (u2 && top_win() < 0) {
        if (shell_pid < 0 && !strcmp(cwd, "/root") && access(cwd, F_OK)) strcpy(cwd, "/");
        u2_open(MENU_MAIN);
    } else if (!u2) {
        for (int i = 0; i < APPS; ++i)
            if (win[i].y < BAR) win[i].y = BAR;
    }
}

static void u2_workspace(int desk, int move)
{
    cancel_discard();
    int id = top_win();
    release_input();
    menu = MENU_CLOSED;
    if (move && id >= 0) u2_home[id] = desk;
    u2_desk = desk;
    u2_next = 0;
}

static void menu_back(void)
{
    if (menu == MENU_QT || menu == MENU_LINUX) {
        sel = menu == MENU_QT ? QT_ITEM : LINUX_ITEM;
        menu = MENU_MAIN;
    } else menu = MENU_CLOSED;
}

/* Serial Enter and menu logout share one interactive shutdown. An active
 * client must be able to ask about unsaved files or reject its close. */
static int request_exit(void)
{
    menu = MENU_CLOSED;
#ifdef NATIVE_DESKTOP
    if (logout_window >= 0) return ACT_NONE;
#endif
    if (dirty && !discard) {
        raise_win(EDIT);
        discard = 1;
        snprintf(note, sizeof note, "Не сохранено! Выйти ещё раз?");
        return ACT_NONE;
    }
    cancel_discard();
#ifdef NATIVE_DESKTOP
    if (close_next_window()) return ACT_NONE;
#endif
    return ACT_EXIT;
}

static int choose(int i)
{
    int qt = menu == MENU_QT, remote = menu == MENU_LINUX;
    menu = MENU_CLOSED;
    if (remote) return open_linux(linux_ids[i]);
    else if (qt && !qt_count) app_open(TERM);
    else if (!qt && i < LOCAL_APPS) app_open(i);
    else if (!qt && i == LINUX_ITEM) linux_menu();
    else if (!qt && i == QT_ITEM) qt_menu();
    else if ((qt || i == 4 || i == 5) && busy) {
        /* wlrun, server and client need three free process slots. */
        back = 0;
        raise_win(TERM);
        say("\nДождитесь завершения команды или нажмите Ctrl+C.\n");
    }
    else if (qt) return qt_request(qt_apps[i]);
    else if (i == 4) return ACT_WINDOWS;
#ifdef NATIVE_DESKTOP
    else if (i == 5) return open_linux(NATIVE_PLOT);
#else
    else if (i == 5) return ACT_PLOT;
#endif
    else return request_exit();
    return ACT_NONE;
}

static int inside(int x, int y, int w, int h)
{
    return mx >= x && mx < x + w && my >= y && my < y + h;
}

static void files_click(const struct win *w)
{
    int y = w->y + TITLE + 8;
    for (int i = 0; i < 4; ++i)
        if (inside(w->x + bx[i], y, bw[i], 28)) {
            if (i < 2) start_naming(i + 1);
            else if (i == 2) naming = 0, go_up();
            else remove_selected();
            return;
        }
    y += 62;
    int i = ftop + (my - y) / 21;
    if (my >= y && my < y + VISIBLE * 21 && i < nent) {
        naming = 0;
        if (i == fsel) open_selected(); else select_entry(i);
    }
}

/* Hit testing and hover share the same visible rows, even on later pages. */
static int menu_count(void)
{
    return menu == MENU_LINUX ? linux_count : menu == MENU_QT ? qt_count : ITEMS;
}

static int menu_row(void)
{
    int first = menu == MENU_LINUX ? linux_first() : menu == MENU_QT ? qt_first() : 0;
    int rows = menu == MENU_LINUX ? LINUX_ROWS : menu == MENU_QT ? QT_ROWS : ITEMS;
    for (int i = 0; i < rows && first+i < menu_count(); ++i)
        if (inside(menu_x, menu_y + 8 + (i + (menu != MENU_MAIN))*ROW, MENU_W, ROW))
            return first+i;
    return -1;
}

static void menu_step(int delta)
{
    int count = menu_count();
    if (count) sel = (sel + count + delta) % count;
}

static void next_page(void)
{
    int next = menu == MENU_LINUX ? linux_first() + LINUX_ROWS : qt_first() + QT_ROWS;
    sel = next < menu_count() ? next : 0;
}

static void toggle_menu(void)
{
    if (u2 && !menu) { u2_open(MENU_MAIN); return; }
    release_input();
    menu = menu ? MENU_CLOSED : MENU_MAIN;
    sel = 0;
}

static int clamp(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

/* An up event belongs to the same client as the corresponding down, even
 * across title bars. On a focus change release all delivered keys first. */
static unsigned char owner[KEY_CNT]; /* index + 1, zero for desktop events */
static unsigned shifts, ctrls, alts;

static void client_event(int i, int type, unsigned code, int value)
{
    const struct win *w = &win[LOCAL_APPS+i];
    if (guest[i].state != YDE_CONNECTED) return;
    if (type == EV_KEY) owner[code] = value ? i+1 : 0;
    linux_input(i, type, code, value, clamp(mx - w->x - 1, 0, APP_WIDTH-1),
                clamp(my - w->y - TITLE - 1, 0, APP_HEIGHT-1));
}

static void release_input(void)
{
    drag = -1;
#ifdef NATIVE_DESKTOP
    native_focus_lost();
#endif
    for (unsigned code = 0; code < KEY_CNT; ++code) {
        if (!owner[code]) continue;
#ifdef NATIVE_DESKTOP
        /* The X proxy releases keys itself, without forwarding the new
           window's cursor position to a client that just lost focus. */
        if (native_xwindow(owner[code]-1)) continue;
#endif
        client_event(owner[code]-1, EV_KEY, code, 0);
    }
    memset(owner, 0, sizeof owner);
    shifts = ctrls = shift = ctrl = 0;
}

static int in_client(const struct win *w)
{
    return inside(w->x + 1, w->y + TITLE + 1, APP_WIDTH, APP_HEIGHT);
}

static int u2_panel_click(void)
{
    if (u2_menu_at(mx)) toggle_menu();
    else if (u2_desk_at(mx) >= 0) u2_workspace(u2_desk_at(mx), 0);
    else {
        menu = MENU_CLOSED;
        switch (u2_action()) {
        case 0: return choose(7);
        case 1: russian = !russian; break;
        case 2:
            app_open(TERM);
            /* Reuse the terminal without overwriting a command being typed. */
            if (!busy && !ilen) {
                wcscpy(input, L"net status");
                ilen = (int)wcslen(input);
                return term_submit();
            }
            break;
        case 3: u2_bell = !u2_bell; u2_ring = u2_bell; break;
        case 4: switch_theme(); break;
        }
    }
    return ACT_NONE;
}

static int click(unsigned code)
{
    int left = code == BTN_LEFT;
    if (u2 && left && my < U2_BAR) return u2_panel_click();
    if (!u2 && left && inside(0, 0, 108, BAR)) { toggle_menu(); return ACT_NONE; }
    if (!u2 && left && inside(W - 56, 0, 56, BAR)) { russian = !russian; return ACT_NONE; }
    if (menu) {
        if (!left) return ACT_NONE;
        if (u2) return u2_click();
        int row = menu_row();
        if (row >= 0) return choose(row);
        if (menu == MENU_QT && !qt_count && inside(menu_x + 20, menu_y + 218, 234, 28))
            return choose(0);
        int y = menu_y + (menu == MENU_LINUX ? 360 : 316);
        if (menu != MENU_MAIN && inside(menu_x + 8, y - 6, 144, 40)) menu_back();
        else if (menu != MENU_MAIN && inside(menu_x + 166, y, 116, 28) &&
                 menu_count() > (menu == MENU_LINUX ? LINUX_ROWS : QT_ROWS)) next_page();
        else menu = MENU_CLOSED;
        return ACT_NONE;
    }
    for (int i = APPS - 1; i >= 0; --i) {
        int id = order[i];
        struct win *w = &win[id];
        if (!visible_window(id) || !inside(w->x, w->y, w->w, w->h)) continue;
        raise_win(id);
        if (u2 && id == TERM) {
            if (left) { drag = id; dx = mx - w->x; dy = my - w->y; }
        } else if (id >= LOCAL_APPS && in_client(w))
            client_event(id-LOCAL_APPS, EV_KEY, code, 1);
        else if (!left) break;
        else if (inside(w->x + w->w - 36, w->y + 4, 28, 28)) hide_window(id, 1);
        else if (id >= LOCAL_APPS && inside(w->x + w->w - 70, w->y + 4, 28, 28))
            hide_window(id, 0);
        else if (my < w->y + TITLE) { drag = id; dx = mx - w->x; dy = my - w->y; }
        else if (id == FILES) files_click(w);
        break;
    }
    return ACT_NONE;
}

/* Positions, hit tests and client coordinates are all in framebuffer
 * pixels. Moving the pointer alone does not invalidate the scene. */
static int ui_move(int x, int y, int wheel)
{
    int action = u2 ? u2_action() : -1;
    int changed = 0;
    mx = x;
    my = y;
    int top = top_win();
    if (drag >= 0) {
        struct win *w = &win[drag];
        int left = clamp(mx - dx, 0, W - w->w);
        int upper = clamp(my - dy, u2 ? U2_BAR : BAR, H - w->h);
        changed = left != w->x || upper != w->y;
        w->x = left;
        w->y = upper;
    } else if (menu && u2) {
        changed = u2_move(wheel);
    } else if (menu) {
        int before = sel, row = menu_row();
        if (wheel) menu_step(wheel > 0 ? -1 : 1);
        else if (row >= 0) sel = row;
        changed = sel != before;
    } else if (top >= LOCAL_APPS && (in_client(&win[top]) ||
               owner[BTN_LEFT] || owner[BTN_MIDDLE] || owner[BTN_RIGHT])) {
        client_event(top-LOCAL_APPS, EV_REL, wheel ? REL_WHEEL : REL_X, wheel);
    }
    /* The second theme's panel highlight and tooltip follow the mouse. */
    return changed || action >= 0 || (u2 && u2_action() >= 0);
}

static void cycle_focus(void)
{
    for (int i = 0; i < APPS; ++i)
        if (visible_window(order[i])) { raise_win(order[i]); break; }
}

static int client_key(int i, const struct input_event *event)
{
#ifdef NATIVE_DESKTOP
    if (event->code < BTN_MISC && guest[i].state == YDE_CONNECTED) {
        owner[event->code] = event->value ? i+1 : 0;
        native_key(i, event);
        if (event->value == 1 && native[i].pending_close) {
            native[i].pending_close = 0;
            return ACT_NONE;
        }
        return ACT_FORWARDED;
    }
#endif
    client_event(i, EV_KEY, event->code, event->value);
    return ACT_NONE;
}

/* value: 1 press, 0 release, 2 repeat */
static int ui_key(const struct input_event *event)
{
    unsigned code = event->code;
    int value = event->value;
    if (code >= KEY_CNT) return ACT_NONE;
    int top = top_win();
#ifdef NATIVE_DESKTOP
    /* One token for the desktop, one per window and one per menu. */
    unsigned focus = menu ? APPS + 2 + menu : top + 2;
    if (!native_key_current(code, value, focus)) return ACT_NONE;
    if (value == 1 && logout_window >= 0) {
        native[logout_window - LOCAL_APPS].pending_close = 0;
        logout_window = -1;
    }
#endif
    if (code == KEY_LEFTALT || code == KEY_RIGHTALT) {
        unsigned bit = code == KEY_LEFTALT ? 1 : 2;
        alts = value ? alts | bit : alts & ~bit;
    }
    if (code == KEY_LEFTSHIFT || code == KEY_RIGHTSHIFT) {
        unsigned bit = code == KEY_LEFTSHIFT ? 1 : 2;
        shifts = value ? shifts | bit : shifts & ~bit;
        shift = shifts != 0;
    }
    if (code == KEY_LEFTCTRL || code == KEY_RIGHTCTRL) {
        unsigned bit = code == KEY_LEFTCTRL ? 1 : 2;
        ctrls = value ? ctrls | bit : ctrls & ~bit;
        ctrl = ctrls != 0;
    }
    if (!value) {
        if (code == BTN_LEFT) drag = -1;
        if (owner[code]) return client_key(owner[code]-1, event);
        return ACT_NONE;
    }
    if (code == BTN_LEFT || code == BTN_RIGHT || code == BTN_MIDDLE)
        return value == 1 ? click(code) : ACT_NONE;

    if (u2) u2_next = 0;
    if (code == KEY_F8) {
        if (value == 1) switch_theme();
    } else if (u2 && ctrl && alts && code >= KEY_1 && code <= KEY_5) {
        if (value == 1) u2_workspace(code - KEY_1, shift);
    } else if (code == KEY_F1 || code == KEY_LEFTMETA) {
        if (value == 1) toggle_menu();
    } else if (code == KEY_F3) {
        if (value == 1) {
            if (menu == MENU_LINUX) menu = MENU_CLOSED;
            else linux_menu();
        }
    } else if (menu && u2) return u2_key(code, value);
    else if (menu) {
        if (code == KEY_UP) menu_step(-1);
        else if (code == KEY_DOWN || code == KEY_TAB) menu_step(1);
        else if ((code == KEY_ENTER || code == KEY_KPENTER) && value == 1) return choose(sel);
        else if (value == 1 && (code == KEY_ESC || (menu != MENU_MAIN && code == KEY_LEFT)))
            menu_back();
        else if (value == 1 && menu == MENU_MAIN && code == KEY_RIGHT) {
            if (sel == QT_ITEM) qt_menu();
            if (sel == LINUX_ITEM) linux_menu();
        } else if (code == KEY_PAGEDOWN && menu != MENU_MAIN) next_page();
    } else if (alts && code == KEY_TAB) {
        if (value == 1) cycle_focus();
    } else if (top >= LOCAL_APPS) {
        if (alts && (code == KEY_F4 || code == KEY_F9)) {
            if (value == 1) hide_window(top, code == KEY_F4);
        } else if (value == 1 || owner[code]) return client_key(top-LOCAL_APPS, event);
    } else if (code == KEY_F2) {
        if (value == 1) russian = !russian;
    } else if (code == KEY_ESC) {
        if (top == FILES && naming) naming = 0;
        else if (top >= 0) hide_window(top, 0);
        else toggle_menu();
    } else if (code == KEY_TAB) {
        if (value == 1) cycle_focus();
    } else if (top == TERM) return term_key(code);
    else if (top == FILES) files_key(code);
    else if (top == EDIT) edit_key(code);
    return ACT_NONE;
}

static uint32_t *front, *previous;
static size_t front_bytes, front_stride;
static int presented, cursor_x, cursor_y;
static int dropped[2];
static struct { int pending, x, y; } motion;
static int keyboard = -1, mouse = -1;
#ifdef NATIVE_DESKTOP
static struct x_pointer_image x_pointer, next_pointer;
static pid_t cursor_pid;
static uint32_t cursor_seq;
#endif

static void release(void)
{
    if (keyboard >= 0) close(keyboard);
    if (mouse >= 0) close(mouse);
    if (front) munmap(front, front_bytes);
#ifdef NATIVE_DESKTOP
    /* Both cached backgrounds will be recomposed on reacquisition. Never
     * carry a private frame into a standalone desktop or final teardown. */
    if (steam_on_canvas) {
        size_t bytes = (size_t)W * H * sizeof *pix;
        explicit_bzero(previous, bytes);
        explicit_bzero(pix, bytes);
        steam_on_canvas = 0;
    }
    explicit_bzero(&x_pointer, sizeof x_pointer);
    explicit_bzero(&next_pointer, sizeof next_pointer);
    cursor_pid = cursor_seq = 0;
    play_presented = 0;
#endif
    keyboard = mouse = -1;
    front = NULL;
}

/* Probe the mode before allocating the canvas or positioning windows.
   Some SVGA II emulators impose a width limit independent of video RAM. */
static void choose_mode(void)
{
    static const int modes[][2] = {{2560,1440}, {1920,1080}, {1280,720}, {1024,768}, {800,600}};
    int fd = open("/dev/fb0", O_RDWR | O_CLOEXEC);
    if (fd < 0) return;
    struct fb_var_screeninfo v;
    if (!ioctl(fd, FBIOGET_VSCREENINFO, &v)) {
        for (int i = 0; i < COUNT(modes); i++) {
            if (modes[i][0] > W || modes[i][1] > H) continue;
            v.xres = v.xres_virtual = modes[i][0];
            v.yres = v.yres_virtual = modes[i][1];
            v.xoffset = v.yoffset = 0;
            v.activate = FB_ACTIVATE_TEST;
            v.bits_per_pixel = 32;
            if (ioctl(fd, FBIOPUT_VSCREENINFO, &v)) {
                if (errno == EINVAL) continue;
                break;
            }
            if ((int)v.xres != W || (int)v.yres != H) {
                fprintf(stderr, "yde: %dx%d unavailable, using %ux%u\n",
                        W, H, v.xres, v.yres);
                W = v.xres;
                H = v.yres;
            }
            break;
        }
    }
    close(fd);
}

static int acquire(void)
{
    int fd = open("/dev/fb0", O_RDWR | O_CLOEXEC);
    if (fd < 0) return -1;
    struct fb_fix_screeninfo f;
    struct fb_var_screeninfo v;
    void *p = MAP_FAILED;
    /* The last unmap restores VGA. Reapply the requested mode on every
     * acquisition, including when a standalone Wayland client exits. */
    if (ioctl(fd, FBIOGET_VSCREENINFO, &v)) goto done;
    if (v.xres != (unsigned)W || v.yres != (unsigned)H || v.bits_per_pixel != 32) {
        v.xres = v.xres_virtual = W;
        v.yres = v.yres_virtual = H;
        v.xoffset = v.yoffset = 0;
        v.bits_per_pixel = 32;
        v.activate = FB_ACTIVATE_NOW;
        if (ioctl(fd, FBIOPUT_VSCREENINFO, &v) || ioctl(fd, FBIOGET_VSCREENINFO, &v))
            goto done;
    }
    if (ioctl(fd, FBIOGET_FSCREENINFO, &f) ||
        v.xres != (unsigned)W || v.yres != (unsigned)H || v.xoffset || v.yoffset ||
        v.bits_per_pixel != 32 || f.line_length < (unsigned)W * 4 || (f.line_length & 3) ||
        f.smem_len < (size_t)f.line_length * H || v.red.offset != 16 ||
        v.green.offset != 8 || v.blue.offset) goto done;
    front_stride = f.line_length / sizeof *front;
    front_bytes = f.smem_len;
    p = mmap(NULL, front_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
done:
    close(fd);
    if (p == MAP_FAILED) return -1;
    front = p;
    presented = 0;
    cursor_x = cursor_y = -1;
    motion.pending = dropped[0] = dropped[1] = 0;
    keyboard = open("/dev/input/event0", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    mouse = open("/dev/input/event1", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    /* A fresh descriptor after wlrun must negotiate again. PS/2 remains
     * relative if the VMware absolute protocol is unavailable. */
    if (mouse >= 0) (void)ioctl(mouse, USHERB_MOUSE_ABSOLUTE, 0);
    return keyboard < 0 || mouse < 0 ? -1 : 0;
}

/* Keep both RAM canvases cursor-free. Compare in cacheable memory and
 * touch only the changed span of a hardware scanline, never its padding.
 * Full composition swaps the canvases; a single client updates in place. */
static void present_row(int x, int y, int width, int keep)
{
    size_t base = (size_t)y * W + x;
    const uint32_t *src = pix + base;
    uint32_t *old = previous + base;
    int first = 0, end = width;
    if (presented) {
        if (!memcmp(src, old, width * sizeof *src)) return;
        while (first < end && src[first] == old[first]) ++first;
        while (end > first && src[end-1] == old[end-1]) --end;
    }
    size_t bytes = (end - first) * sizeof *src;
    if (keep) memcpy(old + first, src + first, bytes);
    memcpy(front + (size_t)y * front_stride + x + first, src + first, bytes);
}

#ifdef NATIVE_DESKTOP
/* Only a focused X client may supply an image, never coordinates. Copy
 * into fixed local storage and validate once, outside the paint loop. */
static int pointer_changed(void)
{
    int id = top_win();
    pid_t pid = 0;
    uint32_t seq = 0;
    const struct desktop_xwindow *client = NULL;
    if (!menu && drag < 0 && native_xwindow(id - LOCAL_APPS) &&
        in_client(&win[id])) {
        int i = id - LOCAL_APPS;
        const struct native_window *w = &native[i];
        if (guest[i].state == YDE_CONNECTED && w->surface && !w->withdrawn && !linux_status(i)) {
            pid = w->pid;
            client = (const struct desktop_xwindow *)w->surface;
            seq = __atomic_load_n(&client->cursor_sequence, __ATOMIC_ACQUIRE);
        }
    }
    if (cursor_pid == pid && cursor_seq == seq) return 0;
    explicit_bzero(&next_pointer, sizeof next_pointer);
    if (client && seq && !(seq & 1)) {
        memcpy(&next_pointer, &client->cursor, sizeof next_pointer);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&client->cursor_sequence, __ATOMIC_RELAXED) != seq) {
            explicit_bzero(&next_pointer, sizeof next_pointer);
            return 0;
        }
        int visible = 0;
        if (next_pointer.width <= X_POINTER_MAX && next_pointer.height <= X_POINTER_MAX &&
            next_pointer.hot_x < next_pointer.width && next_pointer.hot_y < next_pointer.height) {
            for (unsigned j = 0; j < next_pointer.width * next_pointer.height; ++j)
                if (next_pointer.pixels[j] >> 24) { visible = 1; break; }
        }
        if (!visible) next_pointer.width = 0;
    }
    cursor_pid = pid;
    cursor_seq = seq;
    return 1;
}

static uint32_t pointer_over(uint32_t src, uint32_t bg)
{
    unsigned a = src >> 24;
    if (!a) return bg;
    if (a == 255) return src & 0x00ffffff;
    uint32_t out = 0;
    for (unsigned shift = 0; shift <= 16; shift += 8) {
        unsigned c = ((src >> shift) & 255) + (((bg >> shift) & 255) * (255 - a) + 127) / 255;
        out |= (c > 255 ? 255u : c) << shift;
    }
    return out;
}

static void x_pointer_patch(int x, int y, int paint)
{
    int left = x - (int)x_pointer.hot_x, top = y - (int)x_pointer.hot_y;
    int x0 = left < 0 ? 0 : left, y0 = top < 0 ? 0 : top;
    int x1 = clamp(left + (int)x_pointer.width, 0, W);
    int y1 = clamp(top + (int)x_pointer.height, 0, H);
    if (x1 <= x0 || y1 <= y0) return;
    for (int j = y0; j < y1; ++j) {
        uint32_t row[X_POINTER_MAX];
        size_t bytes = (size_t)(x1 - x0) * sizeof *row;
        memcpy(row, previous + (size_t)j*W + x0, bytes);
        if (paint) {
            const uint32_t *p = x_pointer.pixels + (j - top) * x_pointer.width + (x0 - left);
            for (int i = 0; i < x1 - x0; ++i) row[i] = pointer_over(p[i], row[i]);
        }
        memcpy(front + (size_t)j*front_stride + x0, row, bytes);
    }
}
#endif

/* Restore or paint one clipped sprite. A motion only touches the old
 * and new bounds, including when a client changes the shape in place. */
static void cursor_patch(int x, int y, int paint)
{
#ifdef NATIVE_DESKTOP
    if (x_pointer.width) {
        x_pointer_patch(x, y, paint);
        return;
    }
#endif
    static const char shape[][10] = {
        "#", "##", "#o#", "#oo#", "#ooo#", "#oooo#", "#ooooo#", "#oooooo#",
        "#ooooooo#", "#oooo####", "#oo#o#", "#o# #o#", "##  #o#", "     ##"
    };
    uint32_t row[sizeof shape[0] - 1];
    int width = W - x < COUNT(row) ? W - x : COUNT(row);
    for (int j = 0; j < COUNT(shape) && y+j < H; ++j) {
        memcpy(row, previous + (size_t)(y+j)*W + x, width * sizeof *row);
        if (paint) {
            for (int i = 0; i < width && shape[j][i]; ++i) {
                if (shape[j][i] == '#') row[i] = 0x0b0c12;
                if (shape[j][i] == 'o') row[i] = 0xffffff;
            }
        }
        memcpy(front + (size_t)(y+j)*front_stride + x, row, width * sizeof *row);
    }
}

static void present_cursor(int scene_changed)
{
    if (!presented) return;
    int new_shape = 0;
#ifdef NATIVE_DESKTOP
    new_shape = pointer_changed();
#endif
    if (cursor_x != mx || cursor_y != my || new_shape) {
        if (cursor_x >= 0) cursor_patch(cursor_x, cursor_y, 0);
#ifdef NATIVE_DESKTOP
        if (new_shape) x_pointer = next_pointer;
#endif
        cursor_x = mx;
        cursor_y = my;
    } else if (!scene_changed) return;
    cursor_patch(mx, my, 1);
}

#if defined(NATIVE_DESKTOP) && defined(NATIVE_DIAGNOSTICS)
/* A successful XGetImage is not proof of desktop visibility. Associate
   the stable, fully presented top surface with the X11 observer without
   copying any login pixels into the test log. */
static void show_steam_frame(void)
{
    static uint32_t previous_sequence;
    int id = LOCAL_APPS + NATIVE_STEAM;
    struct native_window *w = &native[NATIVE_STEAM];
    if (menu || top_win() != id || (u2 && u2_action() >= 0) ||
        guest[NATIVE_STEAM].state != YDE_CONNECTED || linux_status(NATIVE_STEAM) ||
        !w->surface || w->withdrawn || !w->sequence || (w->sequence & 1) ||
        w->sequence == previous_sequence || win[id].x < 0 || win[id].y < 0 ||
        win[id].x + win[id].w > W || win[id].y + win[id].h > H) return;
    if (__atomic_load_n(&w->surface->sequence, __ATOMIC_ACQUIRE) != w->sequence) return;
    previous_sequence = w->sequence;
    fprintf(stderr, "YDE Steam frame %u\n", w->sequence);
}
#include "../tests/shift_present.inc"
#endif

static void show(void)
{
#ifdef NATIVE_DESKTOP
    int had_steam = steam_on_canvas;
    steam_on_canvas = 0;
    play_presented = 0;
#endif
    ui_draw();
    for (int y = 0; y < H; ++y) present_row(0, y, W, 0);
    uint32_t *tmp = previous;
    previous = pix;
    pix = tmp;
    presented = 1;
#ifdef NATIVE_DESKTOP
    /* After minimization or a workspace switch, previous holds the new
     * scene. Only the now-inactive canvas may contain an old Steam frame.
     * The client continues painting its own surface until it exits. */
    if (had_steam && !steam_on_canvas)
        explicit_bzero(pix, (size_t)W * H * sizeof *pix);
#endif
#if defined(NATIVE_DESKTOP) && defined(NATIVE_DIAGNOSTICS)
    show_steam_frame();
    show_runtime_game();
#endif
}

#ifdef NATIVE_DESKTOP
/* A frame arriving on an unobscured top window typically changes just
 * a few rows. Keep the saved desktop and the framebuffer in sync without
 * recomposing wallpaper, decorations and every other application. */
static void show_client(int id)
{
    const struct win *w = &win[id];
    int i = id - LOCAL_APPS;
    int base = (w->y + TITLE + 1) * W + w->x + 1;
    const uint32_t *src = linux_pixels(i);
    if (i == NATIVE_STEAM) steam_on_canvas = 1;
    for (int row = 0; row < APP_HEIGHT; ++row)
        native_row(pix + base + row * W, src, row);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&native[i].surface->sequence, __ATOMIC_RELAXED) != native[i].sequence)
        return; /* next completed frame will cause another update */
    for (int row = 0; row < APP_HEIGHT; ++row)
        present_row(w->x + 1, w->y + TITLE + 1 + row, APP_WIDTH, 1);
#ifdef NATIVE_DIAGNOSTICS
    if (i == NATIVE_STEAM) show_steam_frame();
    if (i == NATIVE_SHIFT_RT) show_runtime_game();
#endif
}
#endif

/* Give the screen and input to another program, then take them back. */
static int launch(char *const argv[])
{
    release_input();
    alts = 0;
    motion.pending = 0;
    release();
    pid_t pid = fork();
    if (!pid) {
        execv(argv[0], argv);
        perror(argv[0]);
        _exit(127);
    }
    const char *app = !strcmp(argv[0], "/usr/bin/wlrun") && argv[1] ? argv[1] : argv[0];
    char problem[192] = "";
    if (pid < 0) {
        snprintf(problem, sizeof problem, "Не удалось запустить %s: %s", app, strerror(errno));
    } else {
        int status;
        pid_t rc;
        do rc = waitpid(pid, &status, 0); while (rc < 0 && errno == EINTR);
        if (rc < 0)
            snprintf(problem, sizeof problem, "Ошибка ожидания %s: %s", app, strerror(errno));
        else if (!WIFEXITED(status) || WEXITSTATUS(status)) {
            int code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
            snprintf(problem, sizeof problem, "%s: ошибка запуска или работы (код %d)", app, code);
        }
    }
    release_input();
    alts = 0;
    if (acquire()) {
        fputs("yde: Framebuffer or input unavailable after launch\n", stderr);
        return -1;
    }
    if (problem[0]) {
        fprintf(stderr, "yde: %s exited unexpectedly\n", argv[1]);
        launch_error(problem);
    }
    return 0;
}

/* VMware reports the active mode's pixel coordinates, while PS/2 reports
 * signed deltas. One evdev packet can span multiple read() calls. Commit
 * the complete position before routing a button in that same packet. */
static void pointer_axis(int horizontal, int absolute, int value)
{
    if (!motion.pending) {
        motion.x = mx;
        motion.y = my;
        motion.pending = 1;
    }
    int *axis = horizontal ? &motion.x : &motion.y;
    int limit = horizontal ? W : H;
    long next = (absolute ? 0L : (long)*axis) + value;
    *axis = next < 0 ? 0 : next >= limit ? limit - 1 : (int)next;
}

static int commit_motion(void)
{
    if (!motion.pending) return 0;
    motion.pending = 0;
    if (mx == motion.x && my == motion.y) return 0;
    return ui_move(motion.x, motion.y, 0);
}

static int drain(int fd)
{
    int pointer = fd == mouse;
    int *lost = &dropped[pointer];
    struct input_event e[32];
    int forwarded = 0, desktop_changed = 0;
    /* A continuous motion stream must still give the screen a turn.
     * Four batches cover one kernel queue, including partial reports. */
    for (int batch = 0; batch < 4; ++batch) {
        ssize_t n = read(fd, e, sizeof e);
        if (n <= 0) break;
        for (int i = 0; i < (int)(n / sizeof e[0]); ++i) {
            unsigned type = e[i].type, code = e[i].code;
            int value = e[i].value;
            if (type == EV_SYN && code == SYN_DROPPED) {
                desktop_changed = 1;
                *lost = 1;
                if (pointer) motion.pending = 0;
                release_input();
                alts = 0;
            } else if (*lost) {
                *lost = !(type == EV_SYN && code == SYN_REPORT);
            } else if (pointer && type == EV_ABS && (code == ABS_X || code == ABS_Y)) {
                pointer_axis(code == ABS_X, 1, value);
            } else if (pointer && type == EV_REL && (code == REL_X || code == REL_Y)) {
                pointer_axis(code == REL_X, 0, value);
            } else {
                if (pointer && (type == EV_KEY || (type == EV_SYN && code == SYN_REPORT) ||
                                (type == EV_REL && code == REL_WHEEL)))
                    desktop_changed |= commit_motion();
                if (pointer && type == EV_REL && code == REL_WHEEL)
                    desktop_changed |= ui_move(mx, my, value);
                if (type == EV_KEY) {
                    if (pointer && value == 1) present_cursor(0);
                    int action = ui_key(&e[i]);
                    if (action == ACT_FORWARDED) forwarded = 1;
                    else if (action == ACT_NONE) desktop_changed = 1;
                    else {
#ifdef NATIVE_DESKTOP
                        explicit_bzero(e, sizeof e);
#endif
                        return action;
                    }
                }
            }
        }
    }
#ifdef NATIVE_DESKTOP
    explicit_bzero(e, sizeof e);
#endif
    return (pointer || forwarded) && !desktop_changed ? ACT_FORWARDED : ACT_NONE;
}

static int tick(void)
{
    static time_t minute = -1;
    time_t now = time(NULL);
    int changed = u2 && u2_tick();
    if (minute == now / 60) return changed;
    minute = now / 60;
    struct tm *t = localtime(&now);
    if (t) strftime(clock_text, sizeof clock_text, "%H:%M", t);
    t = gmtime(&now);
    if (t) strftime(u2_time, sizeof u2_time, "%H:%M", t);
    return 1;
}

int main(int argc, char **argv)
{
    const char *path = argc && argv[0] ? argv[0] : "";
    const char *base = strrchr(path, '/');
    int start_u2 = !strcmp(base ? base+1 : path, "ushell2");
    if (argc > 1 && !strcmp(argv[1], "--ushell2")) {
        start_u2 = 1;
        --argc;
        ++argv;
    }
    if (argc == 1 && start_u2) W = 1280, H = 720;
    else if (argc == 2 && !strcmp(argv[1], "1024x768")) W = 1024, H = 768;
    else if (argc == 2 && !strcmp(argv[1], "1280x720")) W = 1280, H = 720;
    else if (argc == 2 && !strcmp(argv[1], "1920x1080")) W = 1920, H = 1080;
    else if (argc == 2 && !strcmp(argv[1], "2560x1440")) W = 2560, H = 1440;
    else if (argc != 1 && (argc != 2 || strcmp(argv[1], "800x600"))) {
        fputs("Usage: yde [--ushell2] [800x600|1024x768|1280x720|1920x1080|2560x1440]\n", stderr);
        return 2;
    }
    choose_mode();
    size_t bytes = (size_t)W * H * sizeof *pix;
    pix = malloc(bytes);
    previous = malloc(bytes);
    wall = malloc(bytes);
    if (!pix || !previous || !wall) {
        fputs("yde: Cannot allocate display buffers\n", stderr);
        return 1;
    }
    static char *const windows[] = { "/usr/bin/wlrun", "xdgtest", NULL };
#ifndef NATIVE_DESKTOP
    static char *const plot[] = { "/usr/bin/wlrun", "qtplot", "3", NULL };
    static char *const qt[] = { "/usr/bin/wlrun", qt_path, NULL };
#endif
    ui_init();
#ifdef NATIVE_DESKTOP
    if (getuid() == DESKTOP_UID) {
        strcpy(cwd, DESKTOP_HOME);
        strcpy(dir, DESKTOP_HOME);
    } else if (!access("/home/desktop", F_OK)) strcpy(cwd, "/home/desktop");
#endif
    signal(SIGPIPE, SIG_IGN);
    wmemset(scroll[0], 0, COLS + 1);
    struct utsname os = {0};
    uname(&os);
    snprintf(about[0], 64, "Yaherb DE (yde)");
    snprintf(about[1], 64, "Kernel %.40s", os.release);
    snprintf(about[2], 64, "Arch %.40s", os.machine);
    snprintf(about[3], 64, "Screen %dx%d, software rendering", W, H);
    if (acquire()) {
        release();
        fputs("yde: Framebuffer or input unavailable\n", stderr);
        return 1;
    }
    if (start_u2) {
        mx = W - 80;
        my = H - 60;
        switch_theme();
    } else wallpaper();
    puts("yde ready. Enter in the serial console returns.");
    fflush(stdout);
    int running = 1, result = 0, repaint = 1;
    int serial = STDIN_FILENO, after_cr = 0;
    while (running) {
        int visible;
        int changed = update_linux(&visible);
#ifdef NATIVE_DESKTOP
        if (logout_window >= 0) {
            int i = logout_window - LOCAL_APPS;
            if (guest[i].state != YDE_CONNECTED || native[i].withdrawn) {
                logout_window = -1;
                if (guest[i].state != YDE_DISCONNECTED && !close_next_window()) break;
            }
        }
#endif
        repaint |= tick();
#ifdef NATIVE_DESKTOP
        if (changed >= LOCAL_APPS && !repaint && presented && !menu &&
            top_win() == changed && (!u2 || u2_action() < 0))
            show_client(changed);
        else
#endif
        if (repaint || changed) show();
        present_cursor(repaint || changed);
        struct pollfd p[4] = {
            { keyboard, POLLIN, 0 }, { mouse, POLLIN, 0 }, { serial, POLLIN, 0 },
            { out_fd, POLLIN, 0 }
        };
        int delay = u2 && u2_flash ? 180 : u2 && !menu && top_win() == TERM ? 540 : 1000;
        repaint = 0;
        if (poll(p, 4, visible ? 16 : delay) < 0) {
            if (errno == EINTR) continue;
            result = 1;
            break;
        }
        repaint = p[2].revents || p[3].revents;
        if (p[2].revents) {
            char c;
            ssize_t n = read(serial, &c, 1);
            if (n == 1) {
                /* The serial tty already folds CRLF. Pipes may deliver it
                 * as two records. Never confirm a discard with the LF. */
                int enter = c == '\r' || (c == '\n' && !after_cr);
                after_cr = c == '\r';
                if (enter && request_exit() == ACT_EXIT) break;
            } else if (!n) {
                /* A tty reports Ctrl+D once. A closed pipe will report EOF
                 * forever. Neither event authorizes a discard. */
                after_cr = 0;
                if ((p[2].revents & (POLLHUP | POLLERR)) || !isatty(serial)) serial = -1;
            } else if (errno != EAGAIN && errno != EINTR) serial = -1;
        }
        if (p[3].revents) term_read();
        for (int i = 0; i < 2 && running; ++i) {
            if (!p[i].revents) continue;
            int action = drain(p[i].fd);
            /* Client keystrokes and cursor-only movement leave the scene
             * unchanged. Never suppress concurrent work on another fd. */
            if (action == ACT_FORWARDED) continue;
            repaint = 1;
            if (action == ACT_NONE) continue;
            if (action == ACT_EXIT) running = 0;
            else {
                char *const *argv = windows;
#ifndef NATIVE_DESKTOP
                if (action == ACT_PLOT) argv = plot;
                if (action == ACT_QT) argv = qt;
#endif
                if (launch(argv)) running = 0, result = 1;
            }
            break;                      /* descriptors changed */
        }
    }
    release_input();
#ifdef NATIVE_DESKTOP
    /* A normal logout has already closed the interactive windows.
     * Bound cleanup after a display failure or a withdrawn client. */
    for (int i = 0; i < LINUX_APPS; ++i)
        if (guest[i].state == YDE_CONNECTED && !native[i].withdrawn) native_request_close(i);
    for (int pass = 0; pass < 100; ++pass) {
        int live = 0;
        for (int i = 0; i < LINUX_APPS; ++i) {
            if (guest[i].state != YDE_CONNECTED) continue;
            int state = linux_tick(i);
            if (state < 0 || state == 2) {
                linux_close(i);
                guest[i].state = YDE_STOPPED;
            } else live++;
        }
        if (!live) break;
        usleep(10000);
    }
#endif
    for (int i = 0; i < LINUX_APPS; ++i)
        if (guest[i].state == YDE_CONNECTED) linux_close(i);
    term_stop();
    release();
    free(wall);
    free(previous);
    free(pix);
    return result;
}
