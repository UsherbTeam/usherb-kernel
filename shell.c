/* SPDX-License-Identifier: GPL-2.0-only */
#include "kernel.h"
#include "fs.h"
#include "string.h"
#include <stddef.h>

static char cwd[512] = "/";
static char path[sizeof cwd], line[512], data[FS_MAX_FILE + 1];
static int mount_status;

static void say(const char *s)
{
    console_write(s);
    console_putc('\n');
}

static char *word(char **rest)
{
    char *start = *rest;
    while (*start == ' ') ++start;
    char *p = start;
    while (*p && *p != ' ') ++p;
    if (*p) *p++ = 0;
    while (*p == ' ') ++p;
    *rest = p;
    return start;
}

static int failed(int status)
{
    if (status >= 0) return 0;
    say(fs_error(status));
    return 1;
}

/* Validate directories before traversing ".." or stripping trailing slashes. */
static int resolve(const char *arg)
{
    if (failed(mount_status)) return 0;
    strcpy(path, *arg == '/' ? "/" : cwd);
    size_t n = strlen(path);
    while (*arg) {
        if (*arg == '/') {
            ++arg;
            continue;
        }
        const char *part = arg;
        while (*arg && *arg != '/') ++arg;
        size_t len = (size_t)(arg - part);
        if (len == 1 && part[0] == '.') continue;
        if (len == 2 && part[0] == '.' && part[1] == '.') {
            while (n > 1 && path[n - 1] != '/') --n;
            if (n > 1) --n;
        } else {
            if (len > 255 || n + (n > 1) + len >= sizeof path) {
                say("Path too long");
                return 0;
            }
            if (n > 1) path[n++] = '/';
            memcpy(path + n, part, len);
            n += len;
        }
        path[n] = 0;
        if (*arg && failed(fs_is_dir(path))) return 0;
    }
    return 1;
}

static void entry(const char *name, int dir)
{
    console_write(name);
    say(dir ? "/" : "");
}

static void execute(char *args)
{
    char *cmd = word(&args);
    if (!*cmd) return;
    if (!strcmp(cmd, "help")) {
        say("help  clear  echo TEXT  uname [-a]  pwd  reboot  halt");
        say("ls [DIR]  cd [DIR]  mkdir DIR  cat FILE  touch FILE  rm FILE");
        say("write FILE TEXT   (replace file with one line)");
        return;
    }
    if (!strcmp(cmd, "echo")) {
        say(args);
        return;
    }
    if (!strcmp(cmd, "uname")) {
        say(!*args ? "Usherb" : !strcmp(args, "-a") ?
            "Usherb usherb 0.1 x86_64" : "Usage: uname [-a]");
        return;
    }
    if (!*args) {
        if (!strcmp(cmd, "pwd")) { say(cwd); return; }
        if (!strcmp(cmd, "clear")) { console_clear(); return; }
        if (!strcmp(cmd, "reboot")) machine_reboot();
        if (!strcmp(cmd, "halt")) { say("System halted."); machine_halt(); }
    }

    char *arg = word(&args);
    int status;
    if (!strcmp(cmd, "write")) {
        if (!*arg || !*args) { say("Usage: write FILE TEXT"); return; }
        if (!resolve(arg)) return;
        size_t n = strlen(args);
        if (n >= FS_MAX_FILE) { say("Line too long"); return; }
        memcpy(data, args, n);
        data[n] = '\n';
        data[n + 1] = 0;
        status = fs_write(path, data);
    } else if (*args) {
        say("Unexpected arguments. Try help.");
        return;
    } else if (!strcmp(cmd, "ls")) {
        if (!resolve(arg)) return;
        status = fs_list(path, entry);
    } else if (!strcmp(cmd, "cd")) {
        if (!resolve(*arg ? arg : "/")) return;
        status = fs_is_dir(path);
        if (!status) strcpy(cwd, path);
    } else if (!strcmp(cmd, "mkdir") || !strcmp(cmd, "touch") ||
               !strcmp(cmd, "rm") || !strcmp(cmd, "cat")) {
        if (!*arg) { say("Missing path"); return; }
        if (!resolve(arg)) return;
        if (!strcmp(cmd, "mkdir")) status = fs_mkdir(path);
        else if (!strcmp(cmd, "touch")) status = fs_touch(path);
        else if (!strcmp(cmd, "rm")) status = fs_remove(path);
        else {
            status = fs_read(path, data);
            if (!status) {
                size_t len = strlen(data);
                console_write(data);
                if (len && data[len - 1] != '\n') console_putc('\n');
            }
        }
    } else {
        say("Unknown command. Try help.");
        return;
    }
    failed(status);
}

void shell_run(void)
{
    say("Usherb Kernel 0.1 (x86_64)");
    mount_status = fs_mount();
    if (mount_status < 0) {
        console_write("Filesystem unavailable: ");
        say(fs_error(mount_status));
    }
    say("Type help for commands.");
    for (;;) {
        console_write("root@usherb:");
        console_write(cwd);
        console_write("# ");
        size_t n = 0;
        int overflow = 0;
        for (;;) {
            int c = console_getc();
            if (c == '\n' || c == 3) {
                console_putc('\n');
                line[n] = 0;
                if (c == 3) break;
                if (overflow) say("Input too long. Command cancelled.");
                else execute(line);
                break;
            }
            if (overflow) continue;
            if (c == '\b' || c == 127) {
                if (n) { --n; console_putc('\b'); }
            } else if (c >= 32 && c <= 126) {
                if (n == sizeof line - 1) overflow = 1;
                else { line[n++] = (char)c; console_putc((char)c); }
            }
        }
    }
}
