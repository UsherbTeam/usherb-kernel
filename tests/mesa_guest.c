/* SPDX-License-Identifier: GPL-2.0-only */
/* Optional Native console check. Only the parent owns scanout. Launch a
 * private Mesa vendor in each UID 1000 client and validate its transcript
 * inside that domain before returning a status to the console. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../desktop.h"
#include "../fb3d.h"

#define VENDOR_ROOT "/usr/lib/usherb/mesa-svga"
static int wait_for(pid_t child)
{
    int status;
    pid_t got;
    do got = waitpid(child, &status, 0); while (got < 0 && errno == EINTR);
    return got == child && WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

static int expected_device(void)
{
    int f = open("/dev/fb0", O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (f >= 0) {
        close(f);
        return -1;
    }
    if (errno != EACCES)
        return -1;
    int fd = open(USHERB_3D_DEVICE, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return errno == ENODEV || errno == ENOENT ? 0 : -1;
    struct stat st;
    struct fb3d_texture q = {0};
    int bad = fstat(fd, &st) || !S_ISCHR(st.st_mode) || st.st_rdev != ((240u << 8) | 1);
    int rc = bad ? -1 : ioctl(fd, USHERB_FB_3D_TEX, &q);
    int error = errno;
    close(fd);
    if (bad || q.view.frame.fence)
        return -1;
    if (rc)
        return error == EOPNOTSUPP || error == ENODEV ? 0 : -1;
    if (q.diagnostics.reason != FB3D_ELIGIBLE)
        return -1;
    /* VGPU9 has independent VS and PS version enumerations. */
    return (q.view.frame.fifo_caps & 1) &&
           (q.diagnostics.vs == 7 || q.diagnostics.vs == 9) &&
           (q.diagnostics.ps == 13 || q.diagnostics.ps == 15);
}

static int run_client(int desktop_gl, int eligible, uint32_t previous[12])
{
    int channel[2];
    if (pipe2(channel, O_CLOEXEC))
        return 1;
    pid_t owner = getpid(), child = fork();
    if (!child) {
        close(channel[0]);
        if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0) || getppid() != owner ||
            dup2(channel[1], STDOUT_FILENO) < 0 || dup2(channel[1], STDERR_FILENO) < 0)
            _exit(125);
        close(channel[1]);
        char *const env[] = {
            "PATH=/usr/bin:/bin", "LC_ALL=C", "HOME=/", "MESA_SHADER_CACHE_DISABLE=true",
            "mesa_glthread=false", "LD_LIBRARY_PATH=" VENDOR_ROOT,
            "__EGL_VENDOR_LIBRARY_FILENAMES=" VENDOR_ROOT "/vendor.json", NULL
        };
        char *const args[] = {desktop_gl ? "mesa-svga-gl" : "mesa-svga-check", NULL};
        execve(desktop_gl ? VENDOR_ROOT "/mesa-svga-gl" : VENDOR_ROOT "/mesa-svga-check",
               args, env);
        _exit(126);
    }
    close(channel[1]);
    if (child < 0) {
        close(channel[0]);
        return 1;
    }
    char text[8192];
    size_t used = 0;
    int eof = 0;
    while (used < sizeof text - 1) {
        struct pollfd read_fd = {channel[0], POLLIN, 0};
        int rc = poll(&read_fd, 1, 120000);
        if (rc < 0 && errno == EINTR)
            continue;
        if (rc <= 0 || !(read_fd.revents & (POLLIN | POLLHUP)))
            break;
        ssize_t n = read(channel[0], text + used, sizeof text - 1 - used);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            eof = n == 0;
            break;
        }
        used += (size_t)n;
    }
    if (!eof)
        kill(child, SIGKILL);
    close(channel[0]);
    int code = wait_for(child);
    if (!eof || memchr(text, 0, used))
        return 1;
    text[used] = 0;
    const char prefix[] = "Usherb Mesa device submit triangles=";
    if (!eligible) {
        return code == 77 && strstr(text, "Usherb Mesa device VGPU9 unavailable\n") &&
               strstr(text, "private EGL initialization unavailable\n") &&
               !strstr(text, prefix) ? 77 : 1;
    }
    const char *ok = desktop_gl ? "OpenGL Mesa SVGA3D GLSL VBO FBO glReadPixels OK\n" :
                                  "GLES2 Mesa SVGA3D GLSL VBO FBO glReadPixels OK\n";
    if (code || !strstr(text, ok) || !strstr(text, "Usherb Gallium SVGA (limited)") ||
        strstr(text, "rejected") || strstr(text, "model"))
        return 1;
    char *scan = text;
    static const char *draws[] = {
        "1 fence=", "1 fence=", "2 fence=", "1 fence=", "2 fence=", "3 fence="
    };
    for (unsigned i = 0; i < 6; ++i) {
        char *marker = strstr(scan, prefix);
        if (!marker)
            return 1;
        marker += sizeof prefix - 1;
        if (strncmp(marker, draws[i], 8))
            return 1;
        marker += 8;
        unsigned long n = strtoul(marker, &scan, 10);
        if (!n || n > UINT32_MAX || *scan != '\n')
            return 1;
        for (unsigned j = 0; j < 12; ++j)
            if (previous[j] == n)
                return 1;
        previous[6 * desktop_gl + i] = (uint32_t)n;
    }
    return strstr(scan, prefix) ? 1 : 0;
}

static int verify(void)
{
    if (syscall(USHERB_ENTER_DESKTOP) || geteuid() != DESKTOP_UID ||
        getuid() != DESKTOP_UID || getgid() != DESKTOP_UID || getegid() != DESKTOP_UID)
        return 1;
    int eligible = expected_device();
    if (eligible < 0)
        return 1;
    uint32_t fences[12] = {0};
    for (int api = 0; api < 2; ++api) {
        if (run_client(api, eligible, fences) != (eligible ? 0 : 77))
            return 10 + api;
    }
    return eligible ? 0 : 77;
}

int main(int argc, char **argv)
{
    int wgl = argc == 2 && !strcmp(argv[1], "--wgl");
    if (argc != 1 && !wgl)
        return 2;
    int fb = open("/dev/fb0", O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (fb < 0)
        return errno == ENODEV ? 77 : 1;
    pid_t child = fork();
    if (!child) {
        close(fb);
        _exit(verify());
    }
    int result = child > 0 ? wait_for(child) : 1;
    if (!result) {
        /* Retain scanout exclusively in this parent. Start Xvfb via the
         * ordinary desktop profile, with private GLVND only on its client. */
        pid_t graphics = fork();
        if (!graphics) {
            close(fb);
            char *const env[] = {"PATH=/usr/bin:/bin", "LC_ALL=C", "HOME=/", NULL};
            char *const args[] = {"xsession", "--mesa-glx", NULL};
            execve("/usr/bin/xsession", args, env);
            _exit(126);
        }
        if (graphics < 0 || wait_for(graphics)) result = 12;
    }
    if (!result && wgl) {
        pid_t graphics = fork();
        if (!graphics) {
            /* The only permitted non-window route into GAME is through
             * the Steam domain. Do not run client code, open files or
             * start services in that intermediate profile. */
            close(fb);
            if (syscall(USHERB_ENTER_STEAM) || syscall(USHERB_PRIVATE_TMP) ||
                syscall(USHERB_ENTER_GAME) || syscall(USHERB_PRIVATE_TMP) ||
                syscall(USHERB_IS_STEAM) || syscall(USHERB_IS_GAME) != 1)
                _exit(125);
            char *const env[] = {"PATH=/usr/bin:/bin", "LC_ALL=C", "HOME=" GAME_HOME,
                                 "TMPDIR=" GAME_TMP, NULL};
            char *const args[] = {"winegditest", "--wgl-svga", NULL};
            execve("/usr/bin/winegditest", args, env);
            _exit(126);
        }
        if (graphics < 0 || wait_for(graphics)) result = 13;
    }
    close(fb);
    int residual = open(USHERB_3D_DEVICE, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (residual >= 0) {
        close(residual);
        result = 1;
    } else if (errno != ENODEV && errno != ENOENT) {
        result = 1;
    }
    if (result == 77) {
        puts("Mesa SVGA unavailable for OpenGL and GLES2, no device result");
        return 77;
    }
    if (result) {
        fprintf(stderr, "Mesa SVGA report failed at %s\n",
                result == 10 ? "GLES2" : result == 11 ? "OpenGL" :
                result == 12 ? "GLX X11" : result == 13 ? "Wine WGL" : "isolation");
        return 1;
    }
    puts("Mesa SVGA GLX direct window presentation OK");
    puts("Mesa SVGA OpenGL and GLES2 readback OK, twelve distinct device fences");
    return 0;
}
