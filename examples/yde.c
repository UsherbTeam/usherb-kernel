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
#include "yde_gfx.h"

enum { TERM, FILES, EDIT, ABOUT, APPS };
enum { ACT_NONE, ACT_WINDOWS, ACT_PLOT, ACT_QT, ACT_EXIT };
enum { MENU_CLOSED, MENU_MAIN, MENU_QT };

struct win { int open, x, y, w, h; };
static struct win win[APPS] = {
    { 0, 40, 60, 704, 432 }, { 0, 150, 90, 486, 420 },
    { 0, 220, 130, 540, 380 }, { 0, 230, 190, 400, 210 }
};
static int order[APPS] = { TERM, FILES, EDIT, ABOUT };
static int mx = W / 2, my = H / 2, drag = -1, dx, dy;
static int menu, sel, russian, shift, ctrl;
static char clock_text[6], about[4][64];
static const wchar_t *const names[APPS] = { L"Терминал", L"Файлы", L"Редактор", L"О системе" };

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
    if (c == 27) escape = 1;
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
static char qt_apps[QT_LIMIT][QT_NAME + 1], qt_path[sizeof QT_BIN + QT_NAME];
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
    if (lstat(path, &marker) || !S_ISREG(marker.st_mode) ||
        !(marker.st_mode & 0444) || (marker.st_mode & 0333))
        return 0;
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
        snprintf(qt_path, sizeof qt_path, QT_BIN "%.*s", QT_NAME, name);
        return ACT_QT;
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
    if (!busy && !strncmp(command, "qt", 2) &&
        (!command[2] || command[2] == ' ' || command[2] == '\t')) {
        char *name = command + 2;
        name += strspn(name, " \t");
        size_t len = strlen(name);
        while (len && (name[len-1] == ' ' || name[len-1] == '\t')) name[--len] = 0;
        if (!len) qt_menu();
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

static void raise_win(int id)
{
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
    if (ctrl) { if (code == KEY_S) edit_save(); return; }
    if (!file[0]) return;
    discard = 0;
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
    { 0xf067, L"Приложения Qt" }, { 0xf011, L"Выйти в консоль" }
};
enum { ITEMS = COUNT(items), QT_ITEM = ITEMS - 2,
       MENU_W = 300, MENU_X = (W - MENU_W) / 2, MENU_Y = 120,
       ROW = 44, MENU_H = ITEMS * ROW + 16, QT_ROWS = ITEMS - 3 };

static void ui_init(void)
{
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
        if (win[order[i]].open) return order[i];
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

static void draw_window(int id, int focused)
{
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

static void draw_cursor(void)
{
    static const char *const shape[] = {
        "#", "##", "#o#", "#oo#", "#ooo#", "#oooo#", "#ooooo#", "#oooooo#",
        "#ooooooo#", "#oooo####", "#oo#o#", "#o# #o#", "##  #o#", "     ##"
    };
    for (int j = 0; j < COUNT(shape); ++j)
        for (int i = 0; shape[j][i]; ++i)
            if (shape[j][i] != ' ')
                put(mx + i, my + j, shape[j][i] == '#' ? 0x0b0c12 : 0xffffff, 255);
}

static int qt_first(void) { return sel / QT_ROWS * QT_ROWS; }

static void draw_qt_menu(void)
{
    int x = MENU_X + 20;
    letter(x, MENU_Y + 18, items[QT_ITEM].icon, ACCENT, 0);
    text(x + 30, MENU_Y + 18, items[QT_ITEM].label, TEXT, 1);
    if (!qt_count) {
        text(x, MENU_Y + 78, qt_error ? L"Ошибка чтения /usr/bin" : L"Приложений пока нет", TEXT, 0);
        text(x, MENU_Y + 124, L"В терминале YDE введите:", MUTED, 0);
        text(x, MENU_Y + 154, L"pacman -S qtclock qtcalc", ACCENT, 0);
        button(x, MENU_Y + 218, 234, 0xf120, L"Enter — в терминал");
    } else {
        for (int j = 0; j < QT_ROWS && qt_first() + j < qt_count; ++j) {
            int i = qt_first() + j, y = MENU_Y + 8 + (j + 1) * ROW;
            if (i == sel) box(MENU_X + 8, y, MENU_W - 16, ROW - 4, 10, ACCENT, 56);
            letter(x, y + 10, 0xf15b, i == sel ? ACCENT : MUTED, 0);
            utf(x + 30, y + 10, qt_apps[i], QT_NAME, TEXT, 0);
        }
        text(x, MENU_Y + 282, L"В терминале: qt <имя>", MUTED, 0);
        if (qt_count > QT_ROWS) {
            char page[32];
            snprintf(page, sizeof page, "Ещё  %d/%d", sel/QT_ROWS + 1,
                     (qt_count + QT_ROWS - 1)/QT_ROWS);
            box(MENU_X + 166, MENU_Y + 316, 116, 28, 8, 0xffffff, 20);
            utf(MENU_X + 176, MENU_Y + 320, page, 11, TEXT, 0);
        }
    }
    text(x, MENU_Y + 320, L"Esc — назад", MUTED, 0);
}

static void ui_draw(void)
{
    memcpy(pix, wall, sizeof pix);
    int top = top_win();
    if (top < 0 && !menu) text((W - 21 * CELL) / 2, H - 48, L"F1 — меню приложений", MUTED, 0);
    for (int i = 0; i < APPS; ++i)
        if (win[order[i]].open) draw_window(order[i], order[i] == top && !menu);
    box(0, 0, W, BAR, 0, 0x0d0e15, 215);
    if (menu) box(8, 5, 92, 24, 8, 0xffffff, 28);
    box(18, 12, 10, 10, 3, ACCENT, 255);
    text(36, 7, L"Yaherb", TEXT, 1);
    utf(W / 2 - 22, 7, clock_text, 5, TEXT, 1);
    box(W - 52, 6, 40, 22, 7, 0xffffff, 24);
    text(W - 41, 7, russian ? L"RU" : L"EN", TEXT, 1);
    if (menu) {
        box(0, BAR, W, H - BAR, 0, 0, 90);
        shadow(MENU_X, MENU_Y, MENU_W, MENU_H);
        box(MENU_X, MENU_Y, MENU_W, MENU_H, 14, PANEL, menu == MENU_QT ? 255 : 250);
        if (menu == MENU_QT) draw_qt_menu();
        else for (int i = 0; i < ITEMS; ++i) {
            int y = MENU_Y + 8 + i * ROW;
            if (i == sel) box(MENU_X + 8, y, MENU_W - 16, ROW - 4, 10, ACCENT, 56);
            letter(MENU_X + 20, y + 10, items[i].icon, i == sel ? ACCENT : MUTED, 0);
            text(MENU_X + 50, y + 10, items[i].label, TEXT, 0);
        }
    }
    draw_cursor();
}

static void app_open(int id)
{
    raise_win(id);
    if (id == TERM) term_start();
    if (id == FILES) list();
}

static void menu_back(void)
{
    if (menu == MENU_QT) {
        menu = MENU_MAIN;
        sel = QT_ITEM;
    } else menu = MENU_CLOSED;
}

static int choose(int i)
{
    int qt = menu == MENU_QT;
    menu = MENU_CLOSED;
    if (qt && !qt_count) app_open(TERM);
    else if (!qt && i < APPS) app_open(i);
    else if (!qt && i == QT_ITEM) qt_menu();
    else if ((qt || i == 4 || i == 5) && busy) {
        /* wlrun, server and client need three free process slots. */
        back = 0;
        raise_win(TERM);
        say("\nДождитесь завершения команды или нажмите Ctrl+C.\n");
    }
    else if (qt) return qt_request(qt_apps[i]);
    else if (i == 4) return ACT_WINDOWS;
    else if (i == 5) return ACT_PLOT;
    else if (dirty && !discard) {
        discard = 1;
        raise_win(EDIT);
        snprintf(note, sizeof note, "Не сохранено! Выйти ещё раз?");
    } else return ACT_EXIT;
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
static int menu_row(void)
{
    int qt = menu == MENU_QT;
    int first = qt ? qt_first() : 0;
    int rows = qt ? QT_ROWS : ITEMS;
    for (int i = 0; i < rows; ++i)
        if ((!qt || first+i < qt_count) &&
            inside(MENU_X, MENU_Y + 8 + (i+qt)*ROW, MENU_W, ROW)) return first+i;
    return -1;
}

static int click(void)
{
    if (inside(0, 0, 108, BAR)) { menu = menu ? MENU_CLOSED : MENU_MAIN; sel = 0; return ACT_NONE; }
    if (inside(W - 56, 0, 56, BAR)) { russian = !russian; return ACT_NONE; }
    if (menu) {
        int row = menu_row();
        if (row >= 0) return choose(row);
        if (menu == MENU_QT && !qt_count && inside(MENU_X + 20, MENU_Y + 218, 234, 28))
            return choose(0);
        if (menu == MENU_QT && inside(MENU_X + 8, MENU_Y + 310, 144, 40))
            menu_back();
        else if (menu == MENU_QT && qt_count > QT_ROWS &&
                 inside(MENU_X + 166, MENU_Y + 316, 116, 28)) {
            int next = qt_first() + QT_ROWS;
            sel = next < qt_count ? next : 0;
        } else menu = MENU_CLOSED;
        return ACT_NONE;
    }
    for (int i = APPS - 1; i >= 0; --i) {
        int id = order[i];
        struct win *w = &win[id];
        if (!w->open || !inside(w->x, w->y, w->w, w->h)) continue;
        raise_win(id);
        if (inside(w->x + w->w - 36, w->y + 4, 28, 28)) w->open = 0;  /* state is kept */
        else if (my < w->y + TITLE) { drag = id; dx = mx - w->x; dy = my - w->y; }
        else if (id == FILES) files_click(w);
        break;
    }
    return ACT_NONE;
}

static int clamp(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static void ui_move(int x, int y)
{
    mx = clamp(mx + x, 0, W - 1);
    my = clamp(my + y, 0, H - 1);
    if (drag >= 0) {
        win[drag].x = clamp(mx - dx, 0, W - win[drag].w);
        win[drag].y = clamp(my - dy, BAR, H - win[drag].h);
    }
    if (menu) {
        int row = menu_row();
        if (row >= 0) sel = row;
    }
}

/* value: 1 press, 0 release, 2 repeat */
static int ui_key(unsigned code, int value)
{
    static unsigned shifts, ctrls;
    if (code == KEY_LEFTSHIFT || code == KEY_RIGHTSHIFT) {
        unsigned bit = code == KEY_LEFTSHIFT ? 1 : 2;
        shifts = value ? shifts | bit : shifts & ~bit;
        shift = shifts != 0;
        return ACT_NONE;
    }
    if (code == KEY_LEFTCTRL || code == KEY_RIGHTCTRL) {
        unsigned bit = code == KEY_LEFTCTRL ? 1 : 2;
        ctrls = value ? ctrls | bit : ctrls & ~bit;
        ctrl = ctrls != 0;
        return ACT_NONE;
    }
    if (code == BTN_LEFT) {
        if (value == 1) return click();
        if (!value) drag = -1;
        return ACT_NONE;
    }
    if (!value) return ACT_NONE;
    if (value == 2 && (code == KEY_F1 || code == KEY_LEFTMETA || code == KEY_F2))
        return ACT_NONE;
    int top = top_win();
    if (code == KEY_F1 || code == KEY_LEFTMETA) { menu = menu ? MENU_CLOSED : MENU_MAIN; sel = 0; }
    else if (code == KEY_F2) russian = !russian;
    else if (menu) {
        int count = menu == MENU_QT ? qt_count : ITEMS;
        if (count && code == KEY_UP) sel = (sel + count - 1) % count;
        else if (count && (code == KEY_DOWN || code == KEY_TAB)) sel = (sel + 1) % count;
        else if (code == KEY_ENTER && value == 1) return choose(sel);
        else if (value == 1 && (code == KEY_ESC || (menu == MENU_QT && code == KEY_LEFT)))
            menu_back();
        else if (value == 1 && menu == MENU_MAIN && sel == QT_ITEM && code == KEY_RIGHT)
            qt_menu();
    } else if (code == KEY_ESC) {
        if (top == FILES && naming) naming = 0;
        else if (top >= 0) win[top].open = 0;
        else menu = MENU_MAIN, sel = 0;
    } else if (code == KEY_TAB) {
        for (int i = 0; i < APPS; ++i)
            if (win[order[i]].open) { raise_win(order[i]); break; }
    } else if (top == TERM) return term_key(code);
    else if (top == FILES) files_key(code);
    else if (top == EDIT) edit_key(code);
    return ACT_NONE;
}

enum { BYTES = W * H * 4 };
static uint32_t *front;
static int keyboard = -1, mouse = -1;

static void release(void)
{
    if (keyboard >= 0) close(keyboard);
    if (mouse >= 0) close(mouse);
    if (front) munmap(front, BYTES);
    keyboard = mouse = -1;
    front = NULL;
}

static int acquire(void)
{
    int fd = open("/dev/fb0", O_RDWR | O_CLOEXEC);
    if (fd < 0) return -1;
    struct fb_fix_screeninfo f;
    struct fb_var_screeninfo v;
    void *p = MAP_FAILED;
    if (!ioctl(fd, FBIOGET_FSCREENINFO, &f) && !ioctl(fd, FBIOGET_VSCREENINFO, &v) &&
        v.xres == W && v.yres == H && v.bits_per_pixel == 32 && f.line_length == W * 4)
        p = mmap(NULL, BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return -1;
    front = p;
    keyboard = open("/dev/input/event0", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    mouse = open("/dev/input/event1", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    return keyboard < 0 || mouse < 0 ? -1 : 0;
}

static void show(void)
{
    ui_draw();
    for (int y = 0; y < H; ++y)
        if (memcmp(front + y * W, pix + y * W, W * 4))
            memcpy(front + y * W, pix + y * W, W * 4);
}

/* Give the screen and input to another program, then take them back. */
static int launch(char *const argv[])
{
    release();
    pid_t pid = fork();
    if (!pid) {
        execv(argv[0], argv);
        perror(argv[0]);
        _exit(127);
    }
    char problem[192] = "";
    if (pid < 0) {
        snprintf(problem, sizeof problem, "Не удалось запустить %s: %s", argv[1], strerror(errno));
    } else {
        int status;
        pid_t rc;
        do rc = waitpid(pid, &status, 0); while (rc < 0 && errno == EINTR);
        if (rc < 0)
            snprintf(problem, sizeof problem, "Ошибка ожидания %s: %s", argv[1], strerror(errno));
        else if (!WIFEXITED(status) || WEXITSTATUS(status)) {
            int code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
            snprintf(problem, sizeof problem, "%s: ошибка запуска или работы (код %d)", argv[1], code);
        }
    }
    drag = -1;
    ui_key(KEY_LEFTSHIFT, 0);
    ui_key(KEY_RIGHTSHIFT, 0);
    ui_key(KEY_LEFTCTRL, 0);
    ui_key(KEY_RIGHTCTRL, 0);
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

static int drain(int fd)
{
    static int dropped;
    struct input_event e[32];
    ssize_t n;
    while ((n = read(fd, e, sizeof e)) > 0)
        for (int i = 0; i < (int)(n / sizeof e[0]); ++i) {
            int action = ACT_NONE;
            if (e[i].type == EV_SYN && e[i].code == SYN_DROPPED) {
                dropped = 1;
                drag = -1;
            } else if (dropped) {
                dropped = !(e[i].type == EV_SYN && e[i].code == SYN_REPORT);
            } else if (e[i].type == EV_REL) {
                if (e[i].code == REL_X) ui_move(e[i].value, 0);
                if (e[i].code == REL_Y) ui_move(0, e[i].value);
            } else if (e[i].type == EV_KEY) {
                action = ui_key(e[i].code, e[i].value);
            }
            if (action != ACT_NONE) return action;
        }
    return ACT_NONE;
}

static void tick(void)
{
    time_t now = time(NULL);
    struct tm *t = localtime(&now);
    if (t) strftime(clock_text, sizeof clock_text, "%H:%M", t);
}

int main(void)
{
    static char *const windows[] = { "/usr/bin/wlrun", "xdgtest", NULL };
    static char *const plot[] = { "/usr/bin/wlrun", "qtplot", "3", NULL };
    static char *const qt[] = { "/usr/bin/wlrun", qt_path, NULL };
    ui_init();
    signal(SIGPIPE, SIG_IGN);
    wmemset(scroll[0], 0, COLS + 1);
    struct utsname os = {0};
    uname(&os);
    snprintf(about[0], 64, "Yaherb DE (yde)");
    snprintf(about[1], 64, "Kernel %.40s", os.release);
    snprintf(about[2], 64, "Arch %.40s", os.machine);
    snprintf(about[3], 64, "Screen 800x600, software rendering");
    if (acquire()) {
        release();
        fputs("yde: Framebuffer or input unavailable\n", stderr);
        return 1;
    }
    puts("yde ready. Enter in the serial console returns.");
    fflush(stdout);
    int running = 1, result = 0;
    while (running) {
        tick();
        show();
        struct pollfd p[4] = {
            { keyboard, POLLIN, 0 }, { mouse, POLLIN, 0 }, { STDIN_FILENO, POLLIN, 0 },
            { out_fd, POLLIN, 0 }
        };
        if (poll(p, 4, 1000) < 0) {
            if (errno == EINTR) continue;
            result = 1;
            break;
        }
        if (p[2].revents) {
            char c;
            if (read(STDIN_FILENO, &c, 1) <= 0 || c == '\r' || c == '\n') break;
        }
        if (p[3].revents) term_read();
        for (int i = 0; i < 2 && running; ++i) {
            if (!p[i].revents) continue;
            int action = drain(p[i].fd);
            if (action == ACT_NONE) continue;
            if (action == ACT_EXIT) running = 0;
            else {
                char *const *argv = action == ACT_WINDOWS ? windows : action == ACT_PLOT ? plot : qt;
                if (launch(argv)) running = 0, result = 1;
            }
            break;                      /* descriptors changed */
        }
    }
    term_stop();
    release();
    return result;
}
