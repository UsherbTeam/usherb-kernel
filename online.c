/* SPDX-License-Identifier: GPL-2.0-only */
#include "online.h"
#include "net.h"
#include "bridge.h"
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

static int fetch_package(unsigned long op, const char *name)
{
    if (!user_str((unsigned long)name, 64) || !pkg_valid_name(name, strlen(name)))
        return error("Invalid package name");
    int cache = op == CACHE_APT || op == CACHE_PACMAN;
    int deb = op == ADD_APT || op == CACHE_APT;
    char archive[101];
    if (cache) {
        strcpy(archive, PKG_CACHE_DIR);
        strcpy(archive + strlen(archive), name);
        strcpy(archive + strlen(archive), deb ? PKG_DEB_SUFFIX : PKG_ARCH_SUFFIX);
    }
    if (cache ? pkg_lookup(archive, NULL) != NULL : pkg_installed(name)) {
        vfs_output(1, cache ? "Already downloaded: " : "Already installed: ");
        vfs_output(1, cache ? archive : name);
        vfs_output(1, "\n");
        return 0;
    }
    unsigned limit;
    unsigned char *data = pkg_buffer(&limit);
    if (!data) return error("Package disk unavailable or read-only");
    if (!limit) return error("Package disk is full");

    char path[96];
    strcpy(path, cache ? "/v1/cache/" : "/v1/");
    strcpy(path + strlen(path), deb ? "apt/" : "pacman/");
    strcpy(path + strlen(path), name);
    /* The read-only boot catalog contains only installer payloads. A client
       becomes visible to execve and YDE only after the package disk commit. */
    const unsigned char *bundle = NULL;
    unsigned long bytes = 0;
    if (!cache && !deb) {
        char local[96] = "/usr/lib/usherb-repo/";
        strcpy(local + strlen(local), name);
        strcpy(local + strlen(local), ".tar");
        bundle = pkg_lookup(local, &bytes);
    }
    int n;
    if (bundle) {
        if (!bytes || bytes > limit) return error("Not enough space on the package disk");
        vfs_output(2, "Installing from Usherb Qt repository...\n");
        memcpy(data, bundle, bytes);
        n = bytes;
    } else {
#ifdef NATIVE_DESKTOP
        return error("Offline desktop repository. Check pacman -Sl for available packages.");
#else
        if (net_init()) return error("Network offline. Check NAT and DHCP");
        vfs_output(2, deb ? "Downloading via host APT...\n" :
                   !strcmp(name, "qtpaint") ? "Downloading Usherb Qt package (SHA-256)...\n" :
                                              "Downloading Arch package (SHA-256)...\n");
        char host[16];
        if (net_vm_host(host) == 0) {
            const char *failure;
            n = bridge_fetch(host, path, data, limit, &failure);
            if (n < 0) {
                if (failure == net_error())
                    vfs_output(2, "Check vmware-packages.py on the VMnet8 host. ");
                return error(failure);
            }
        } else {
            n = net_http("10.0.2.100", 8080, path, data, limit);
        }
#endif
    }
    if (n < 0 && !strcmp(net_error(), "HTTP body exceeds buffer"))
        return error("Not enough space on the package disk");
    if (n < 0) return error(net_error());
    if (n >= 6 && n < 256 && !memcmp(data, "ERROR ", 6)) {
        data[n] = 0;
        return error((char *)data + 6);
    }
    int result = cache ? pkg_store_cache(n, archive) : pkg_store(n, name);
    if (result == -2) return error("Package disk write failed. Restart to check the disk");
    if (result == -3) return error("File conflict with an installed package");
    if (result) return error(cache ? "Invalid cache archive or file index full" :
                                     "Invalid package or file index full");
    vfs_output(1, cache ? "Downloaded: " : "Installed: ");
    vfs_output(1, cache ? archive : name);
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
    if (op == ADD_APT || op == ADD_PACMAN || op == CACHE_APT || op == CACHE_PACMAN)
        return fetch_package(op, (const char *)arg);
    if (op == GUI_REQUEST) {
#ifdef NATIVE_DESKTOP
        return -95;
#else
        char host[16], url[96];
        const char *failure;
        if (!user_str(arg, sizeof url) || !user_writable(path, GUI_CAPACITY)) return -14;
        strcpy(url, (const char *)arg);
        if (strncmp(url, "/gui/", 5)) return -22;
        if (net_init() || net_vm_host(host)) return -100;
        int n = bridge_fetch(host, url, (unsigned char *)path, GUI_CAPACITY, &failure);
        return n > 0 ? n : -5;
#endif
    }
    if (op == NET_STATUS) {
        if (!process_uid()) (void)net_init();
        char status[128];
        int rc = net_status(status);
        vfs_output(rc ? 2 : 1, status);
        return rc;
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
