/* SPDX-License-Identifier: GPL-2.0-only */
/* Included by the private Usherb winsys, never by the system GL loader. */
#define US_DRIVER "Usherb Gallium SVGA (limited)"
#define US_TRANSPORT "device"

static int us_open(void)
{
   if (getuid() != 1000 || geteuid() != 1000 ||
       getgid() != 1000 || getegid() != 1000)
      return -1;
   int fd = open(USHERB_3D_DEVICE, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
   if (fd < 0)
      return -1;
   struct stat st;
   if (fstat(fd, &st) || !S_ISCHR(st.st_mode) || st.st_rdev != ((240u << 8) | 1)) {
      close(fd);
      return -1;
   }
   return fd;
}

static int us_ioctl(int fd, unsigned long op, void *arg)
{
   return ioctl(fd, op, arg);
}

static void us_close(int fd)
{
   close(fd);
}
