/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_STEAM_COMPONENTS_H
#define USHERB_STEAM_COMPONENTS_H
/* Preflight files loaded after exec, before giving a persistent client
 * its display. Only metadata from the read-only system disk is trusted.
 * This is a point-in-time consistency check, not a seal on future reads. */
#include <errno.h>
#include <fcntl.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int steam_ui_file(int directory, const char *name, size_t size, const char *expected)
{
    if (size < 8 || size > (512u << 20) || strlen(expected) != 64) return 0;
    int fd = openat(directory, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return 0;
    struct stat a, b;
    enum { CHUNK = 128 * 1024 };
    unsigned char *buf = malloc(CHUNK);
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    int ok = buf && ctx && !fstat(fd, &a) && S_ISREG(a.st_mode) &&
             a.st_uid == getuid() && a.st_size == (off_t)size &&
             EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) == 1;
    for (size_t left = size; ok && left;) {
        ssize_t n = read(fd, buf, left < CHUNK ? left : CHUNK);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0 || EVP_DigestUpdate(ctx, buf, (size_t)n) != 1) { ok = 0; break; }
        left -= (size_t)n;
    }
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned bytes;
    ok = ok && !read(fd, buf, 1) && !fstat(fd, &b) &&
         a.st_dev == b.st_dev && a.st_ino == b.st_ino && a.st_size == b.st_size &&
         a.st_mtim.tv_sec == b.st_mtim.tv_sec && a.st_mtim.tv_nsec == b.st_mtim.tv_nsec &&
         EVP_DigestFinal_ex(ctx, digest, &bytes) == 1 && bytes == 32;
    EVP_MD_CTX_free(ctx);
    free(buf);
    if (close(fd) || !ok) return 0;
    char actual[65];
    for (unsigned i = 0; i < bytes; ++i) snprintf(actual + i * 2, 3, "%02x", digest[i]);
    return !strcmp(actual, expected);
}

/* No user-provided filenames. Never combine helper versions from two
 * releases of the updater. Linked members of the bridge ZIP are not
 * represented as regular files in this manifest. */
static int steam_ui_check(int directory, FILE *manifest, const char *client)
{
    static const char *const files[] = {
        "steamclient.so", "steamui.so", "steamwebhelper", "steamwebhelper.sh", "libcef.so"
    };
    char key[65], name[48], sha[65];
    size_t bytes;
    int rc;
    unsigned seen = 0;
    while ((rc = fscanf(manifest, "%64s %47s %zu %64s", key, name, &bytes, sha)) == 4) {
        if (strcmp(key, client)) continue;
        unsigned i = 0;
        while (i < sizeof files / sizeof *files && strcmp(files[i], name)) ++i;
        if (i == sizeof files / sizeof *files || (seen & (1u << i))) return 0;
        if (!steam_ui_file(directory, files[i], bytes, sha)) {
            fprintf(stderr, "Steam UI preflight failed for %s\n", files[i]);
            return 0;
        }
        seen |= 1u << i;
    }
    if (rc != EOF || ferror(manifest) || (seen & 7) != 7) return 0;
    return __builtin_popcount(seen);
}
#endif
