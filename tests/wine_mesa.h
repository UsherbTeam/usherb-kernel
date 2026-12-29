/* SPDX-License-Identifier: GPL-2.0-only */
/* Optional guest WGL profile. No system GL config or global vendor. */
#ifndef USHERB_WINE_MESA_H
#define USHERB_WINE_MESA_H
#define WGL_VENDOR "/usr/lib/usherb/mesa-svga"
#define GLX_CHECK WGL_VENDOR "/mesa-svga-glx"
#define GLX_OK "Private GLX SVGA3D two X11 swaps OK\n"
enum { WGL_LOG_LIMIT = 8192 };

/* Called in the two disposable clients only. Xvfb uses its ordinary
 * server libraries. The caller has already cleared the environment. */
static int mesa_client(int wine)
{
    return !setenv("LD_LIBRARY_PATH", wine ? WGL_VENDOR ":" WINE_DIR : WGL_VENDOR, 1) &&
           !setenv("__GLX_VENDOR_LIBRARY_NAME", "usherb_svga", 1) &&
           !setenv("MESA_SHADER_CACHE_DISABLE", "true", 1) &&
           !setenv("mesa_glthread", "false", 1) &&
           (!wine || !setenv("WINE_USE_EGL", "0", 1)) &&
           dup2(STDOUT_FILENO, STDERR_FILENO) == STDERR_FILENO;
}

/* Two native GLX submissions first, then three through Valve Wine.
 * Only the trusted, fixed test programs can supply these transcripts.
 * Never repeat client logs, display secrets or the vendor environment. */
static int mesa_result(char *data, size_t n, int wine)
{
    static uint32_t fences[5];
    if (!n || n >= WGL_LOG_LIMIT || memchr(data, 0, n)) return 0;
    data[n] = 0;
    const char *success = wine ? modes[WGL_SVGA].expected : GLX_OK;
    const char *line = strstr(data, success);
    if (!line || (line != data && line[-1] != '\n') || strstr(line + 1, success) ||
        strstr(data, "rejected") || strstr(data, "model") || strstr(data, "llvmpipe") ||
        strstr(data, "softpipe") || strstr(data, "swrast") ||
        (!wine && (!strstr(data, "GLX private renderer=") ||
                   !strstr(data, "Usherb Gallium SVGA (limited)")))) return 0;
    const char prefix[] = "Usherb Mesa device submit triangles=";
    char *next = data;
    for (unsigned i = wine ? 2 : 0; i < (wine ? 5u : 2u); ++i) {
        char *p = strstr(next, prefix);
        if (!p || (p != data && p[-1] != '\n')) return 0;
        p += sizeof prefix - 1;
        if (strncmp(p, wine ? "3 fence=" : "1 fence=", 8)) return 0;
        p += 8;
        if (*p < '1' || *p > '9') return 0;
        unsigned long fence = strtoul(p, &next, 10);
        if (!fence || fence > UINT32_MAX || *next != '\n') return 0;
        for (unsigned j = 0; j < i; ++j) if (!fences[j] || fences[j] == fence) return 0;
        fences[i] = (uint32_t)fence;
    }
    return !strstr(next, prefix);
}

/* This command is safe to invoke only after the parent has established
 * the isolated GAME domain. Recheck direct GLX on this exact display. */
static int mesa_ready(void)
{
    int channel[2];
    if (!game_launcher_installed(GLX_CHECK) || pipe2(channel, O_CLOEXEC)) return 0;
    pid_t parent = getpid(), child = fork();
    if (!child) {
        guard(parent, 1);
        close(channel[0]);
        if (dup2(channel[1], STDOUT_FILENO) != STDOUT_FILENO || !mesa_client(0)) _exit(125);
        close(channel[1]);
        execl(GLX_CHECK, "mesa-svga-glx", "--verify", (char *)NULL);
        _exit(126);
    }
    close(channel[1]);
    size_t used = 0;
    int eof = 0;
    char log[WGL_LOG_LIMIT];
    while (child > 0 && used < sizeof log) {
        struct pollfd read_fd = {channel[0], POLLIN, 0};
        int rc = poll(&read_fd, 1, 120000);
        if (rc < 0 && errno == EINTR) continue;
        if (rc <= 0 || !(read_fd.revents & (POLLIN | POLLHUP))) break;
        ssize_t got = read(read_fd.fd, log + used, sizeof log - used);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) { eof = !got; break; }
        used += (size_t)got;
    }
    close(channel[0]);
    if (child < 0) return 0;
    if (!eof) kill(child, SIGKILL);
    int status;
    pid_t got;
    do got = waitpid(child, &status, 0); while (got < 0 && errno == EINTR);
    return got == child && WIFEXITED(status) && !WEXITSTATUS(status) &&
           eof && mesa_result(log, used, 0);
}
#endif
