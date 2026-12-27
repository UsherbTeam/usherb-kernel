/* SPDX-License-Identifier: GPL-2.0-only */
#include "online.h"
#include "net.h"
#include "packages.h"
#include "runtime.h"
#include "string.h"
#include "vfs.h"

static int error(const char *s)
{
    vfs_output(2, s);
    vfs_output(2, "\n");
    return -1;
}

static int install(unsigned long op, const char *name)
{
    if (!user_str((unsigned long)name, 64) || !*name) return error("Invalid package name");
    for (unsigned i = 0; name[i]; ++i) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              (i && strchr("+._-", c)))) return error("Invalid package name");
    }
    if (pkg_installed(name)) {
        vfs_output(1, "Already installed: ");
        vfs_output(1, name);
        vfs_output(1, "\n");
        return 0;
    }
    if (net_init()) return error("Network offline. Start with sh run.sh");
    unsigned limit;
    unsigned char *data = pkg_buffer(&limit);
    if (!data) return error("Package disk unavailable or read-only");
    if (!limit) return error("Package disk is full");

    char path[80];
    strcpy(path, op == ADD_APT ? "/v1/apt/" : "/v1/pacman/");
    strcpy(path + strlen(path), name);
    vfs_output(2, op == ADD_APT ? "Downloading via host APT...\n" :
                                  "Downloading via host Pacman...\n");
    int n = net_http("10.0.2.100", 8080, path, data, limit);
    if (n < 0 && !strcmp(net_error(), "HTTP body exceeds buffer"))
        return error("Not enough space on the package disk");
    if (n < 0) return error(net_error());
    if (n >= 6 && n < 256 && !memcmp(data, "ERROR ", 6)) {
        data[n] = 0;
        return error((char *)data + 6);
    }
    int result = pkg_store(n, name);
    if (result == -2) return error("Package disk write failed. Restart to check the disk");
    if (result == -3) return error("File conflict with an installed package");
    if (result) return error("Invalid package or file index full");
    vfs_output(1, "Installed: ");
    vfs_output(1, name);
    vfs_output(1, "\n");
    return 0;
}

static int lookup(const char *host)
{
    unsigned char ip[4];
    if (net_dns(host, ip)) return error(net_error());
    char addr[17], *p = addr;
    for (int i = 0; i < 4; ++i) {
        unsigned n = ip[i];
        if (i) *p++ = '.';
        if (n >= 100) *p++ = '0' + n / 100;
        if (n >= 10) *p++ = '0' + (n / 10) % 10;
        *p++ = '0' + n % 10;
    }
    *p++ = '\n';
    *p = 0;
    vfs_output(1, addr);
    return 0;
}

long online_call(unsigned long op, unsigned long arg, unsigned long path)
{
    if (op == ADD_APT || op == ADD_PACMAN) return install(op, (const char *)arg);
    if (op == NET_STATUS) {
        if (net_init()) return error("Network offline");
        vfs_output(1, "rtl8139 10.0.2.15/24 gateway 10.0.2.2 dns 10.0.2.3\n");
        return 0;
    }
    if (!user_str(arg, 255)) return -14;
    if (op == NET_DNS) return lookup((const char *)arg);
    if (op != NET_GET) return -22;
    if (!user_str(path, 1025)) return -14;
    /* Text only. Do not pass terminal escapes or binary controls through. */
    static unsigned char page[65537];
    int n = net_http((const char *)arg, 80, (const char *)path, page, sizeof page - 1);
    if (n < 0) return error(net_error());
    for (int i = 0; i < n; ++i)
        if ((page[i] < 32 && page[i] != '\n' && page[i] != '\t') || page[i] > 126)
            page[i] = ' ';
    page[n] = 0;
    vfs_output(1, (const char *)page);
    if (!n || page[n - 1] != '\n') vfs_output(1, "\n");
    return 0;
}
