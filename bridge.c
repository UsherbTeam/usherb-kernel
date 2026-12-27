/* SPDX-License-Identifier: GPL-2.0-only */
/* Optional paired VMnet8 service. Bind each direction to a fresh challenge
 * and the whole package path. Never expose the disk key through a syscall. */
#include <stdint.h>
#include "bridge.h"
#include "ide.h"
#include "net.h"
#include "sha256.h"
#include "string.h"

static void tag(const uint8_t key[32], const char *direction, const char *request,
                const uint8_t *body, unsigned len, SHA256_HASH *result)
{
    /* RFC 2104, fixed 32-byte key. Stream the body without a second copy. */
    uint8_t pad[64];
    Sha256Context ctx;
    for (unsigned i = 0; i < 64; ++i) pad[i] = (i < 32 ? key[i] : 0) ^ 0x36;
    Sha256Initialise(&ctx);
    Sha256Update(&ctx, pad, 64);
    Sha256Update(&ctx, direction, strlen(direction));
    Sha256Update(&ctx, request, strlen(request));
    if (len) Sha256Update(&ctx, body, len);
    Sha256Finalise(&ctx, result);
    for (unsigned i = 0; i < 64; ++i) pad[i] ^= 0x36 ^ 0x5c;
    Sha256Initialise(&ctx);
    Sha256Update(&ctx, pad, 64);
    Sha256Update(&ctx, result->bytes, 32);
    Sha256Finalise(&ctx, result);
    memset(&ctx, 0, sizeof ctx);
    memset(pad, 0, sizeof pad);
}

static void hex(char *out, const uint8_t *p, unsigned n)
{
    static const char digits[] = "0123456789abcdef";
    for (unsigned i = 0; i < n; ++i) {
        *out++ = digits[p[i] >> 4];
        *out++ = digits[p[i] & 15];
    }
    *out = 0;
}

static int challenge(char *out)
{
    uint32_t features;
    __asm__ volatile ("cpuid" : "=c"(features) : "a"(1) : "ebx", "edx");
    if (!(features & (1u << 30))) return -1;
    for (unsigned i = 0; i < 2; ++i) {
        uint64_t word;
        unsigned char ok;
        for (unsigned j = 0; ; ++j) {
            __asm__ volatile ("rdrand %0; setc %1" : "=r"(word), "=qm"(ok) :: "cc");
            if (ok) break;
            if (j >= 9) return -1;
        }
        hex(out + i * 16, (const uint8_t *)&word, 8);
    }
    return 0;
}

int bridge_fetch(const char *host, const char *path, unsigned char *data,
                 unsigned limit, const char **error)
{
    char url[224] = "/v2/";
    char *req = url + 4 + 64 + 1;
    *error = "Invalid package request or insufficient space";
    if (strlen(path) >= 96 || limit <= 32) return -1;
    *error = "VMware online packages need RDRAND";
    if (challenge(req)) return -1;
    strcpy(req + 32, path);
    uint8_t key[32];
    *error = "Power off and run vmware-packages.py on the host to pair online packages";
    if (ide_bridge_key(key)) return -1;

    SHA256_HASH value;
    tag(key, "request:", req, NULL, 0, &value);
    hex(url + 4, value.bytes, 32);
    req[-1] = '/';
    int n = net_http(host, 18080, url, data, limit);
    if (n > 32) {
        n -= 32;
        tag(key, "response:", req, data, n, &value);
        unsigned diff = 0;
        for (unsigned i = 0; i < 32; ++i) diff |= value.bytes[i] ^ data[n + i];
        if (diff) n = 0;
    } else if (n >= 0) n = 0;
    memset(key, 0, sizeof key);
    if (n < 0) *error = "VMnet8 package bridge unreachable. Start vmware-packages.py on the host";
    if (!n) *error = "Package bridge authentication failed. Disk unchanged";
    return n > 0 ? n : -1;
}
