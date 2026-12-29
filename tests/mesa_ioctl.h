/* SPDX-License-Identifier: GPL-2.0-only */
/* Standalone build test only. Emulate the narrow ioctl on the final
 * clipped vertex list. No GL entry point, Mesa stage or VGPU packet is
 * mocked. Never include this header in the guest driver. */
#define US_DRIVER "Usherb Gallium SVGA (host ioctl model)"
#define US_TRANSPORT "model"
#define US_TRACE_COMPILED_TEST 1

static int us_open(void)
{
   return 117;
}

static void us_close(int fd)
{
   (void)fd;
}

static int us_test_mode(const char *name)
{
   const char *selected = getenv("USHERB_MESA_TEST");
   return selected && !strcmp(name, selected);
}

struct us_sample {
   double x, y, z, inv_w;
   uint32_t rgb;
};

static double us_area(struct us_sample a, struct us_sample b, double x, double y)
{
   return (b.x-a.x) * (y-a.y) - (b.y-a.y) * (x-a.x);
}

static int us_ioctl(int fd, unsigned long op, void *arg)
{
   static uint32_t sequence;
   if (fd != 117)
      return -1;
   if (op == USHERB_FB_3D_TEX) {
      struct fb3d_texture *q = arg;
      if (q->view.frame.count || us_test_mode("absent"))
         return -1;
      q->diagnostics.reason = FB3D_ELIGIBLE;
      q->diagnostics.vram_bytes = 128u << 20;
      q->diagnostics.vs = us_test_mode("sm2") ? SVGA3DVSVERSION_20 : SVGA3DVSVERSION_30;
      q->diagnostics.ps = SVGA3DPSVERSION_30;
      q->view.frame.hw_version = SVGA3D_HWVERSION_WS8_B1;
      q->view.frame.caps = SVGA_CAP_3D;
      q->view.frame.fifo_caps = SVGA_FIFO_CAP_FENCE;
      q->view.frame.fence = us_test_mode("query-fence");
      return 0;
   }
   if (op != USHERB_FB_3D_SIZE || us_test_mode("error"))
      return -1;
   struct fb3d_frame_size *r = arg;
   unsigned w = r->width, h = r->height;
   struct fb3d_frame *f = &r->frame;
   if (!f->count || f->count > FB3D_MAX_TRIANGLES || f->fence ||
       w < 64 || w > FB3D_MAX_WIDTH || h < 64 || h > FB3D_MAX_HEIGHT)
      return -1;
   const struct fb3d_clip_vertex *v = (void *)(uintptr_t)f->vertices;
   uint32_t *p = (void *)(uintptr_t)f->pixels;
   double *depth = malloc(w * h * sizeof *depth);
   if (!depth)
      return -1;
   for (unsigned i = 0; i < w * h; i++) {
      depth[i] = 1.0;
      p[i] = 0xff000000u | f->background;
   }
   for (unsigned tri = 0; tri < f->count; ++tri, v += 3) {
      struct us_sample a[3];
      for (int j = 0; j < 3; j++) {
         if (v[j].w <= 0 || v[j].z < 0 || v[j].z > v[j].w || (v[j].rgb >> 24)) {
            free(depth);
            return -1;
         }
         double inv = 1.0/v[j].w;
         a[j] = (struct us_sample) {
            (1 + v[j].x*inv)*w/2, (1 - v[j].y*inv)*h/2, v[j].z*inv, inv, v[j].rgb
         };
      }
      double area = us_area(a[0], a[1], a[2].x, a[2].y);
      if (area == 0.0)
         continue;
      for (unsigned y = 0; y < h; ++y) {
         for (unsigned x = 0; x < w; ++x) {
            double b[3], z = 0, q = 0;
            bool inside = true;
            for (int j = 0; j < 3; j++) {
               b[j] = us_area(a[(j+1)%3], a[(j+2)%3], x+0.5, y+0.5) / area;
               inside &= b[j] >= 0;
               z += b[j] * a[j].z;
               b[j] *= a[j].inv_w;
               q += b[j];
            }
            unsigned i = y*w + x;
            if (!inside || z > depth[i] || q <= 0)
               continue;
            uint32_t color = 0xff000000u;
            for (unsigned shift = 0; shift < 24; shift += 8) {
               double c = 0;
               for (int j = 0; j < 3; j++)
                  c += b[j] * ((a[j].rgb >> shift) & 255);
               color |= (uint32_t)(c/q + 0.5) << shift;
            }
            depth[i] = z;
            p[i] = color;
         }
      }
   }
   free(depth);
   if (us_test_mode("corrupt"))
      memset(p, 0, w * h * sizeof *p);
   if (us_test_mode("wrong-color"))
      for (unsigned i = 0; i < w * h; i++) p[i] ^= 0x00ffffff;
   if (!us_test_mode("no-fence"))
      f->fence = us_test_mode("stale") && sequence ? sequence : ++sequence;
   return 0;
}
