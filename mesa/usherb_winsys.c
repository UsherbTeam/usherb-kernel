/* SPDX-License-Identifier: GPL-2.0-only */
/* Experimental offscreen winsys for Mesa 26.0.0 Gallium SVGA.
 * The Mesa command stream is private CPU data, never a hardware queue.
 * Only homogeneous coordinates and opaque RGB cross the kernel ABI. */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include "pipe/p_screen.h"
#include "pipe-loader/pipe_loader_priv.h"
#include "svga_public.h"
#include "svga_winsys.h"
#include "svga3d_shaderdefs.h"
#include "fb3d.h"
#include "usherb_io.h"

enum { US_PROGRAMS = 32, US_TOKENS = 512, US_CONSTANTS = 256,
       US_REFS = 1024, US_COMMAND_BYTES = 256 * 1024 };

struct us_screen {
   struct svga_winsys_screen base;
   int fd;
   struct fb3d_texture caps;
   uint32_t last;
   bool failed;
};

/* A surface and a transfer buffer have disjoint token types. Keep
 * storage alive from the first relocation to the end of the batch.
 * Mesa may fill upload boxes after commit and before flush. */
struct us_storage {
   atomic_uint refs;
   unsigned width, height, size;
   SVGA3dSurfaceFormat format;
   bool surface, ready;
   unsigned char *data;
};

struct us_shader {
   uint32_t code[US_TOKENS];
   unsigned words;
};

struct us_vec { float f[4]; };
struct us_context {
   struct svga_winsys_context base;
   struct us_screen *screen;
   uint32_t stream[US_COMMAND_BYTES / 4];
   unsigned used, pending, reserved_refs, nrefs;
   struct us_storage *refs[US_REFS];
   struct us_storage *color, *depth;
   struct us_shader shader[2][US_PROGRAMS];
   struct us_vec constants[2][US_CONSTANTS];
   unsigned bound[2];
   uint32_t render[SVGA3D_RS_MAX];
   SVGA3dRect viewport;
   uint32_t clear;
   bool cleared, depth_cleared, full_z;
   /* Resolved vertices outlive the batch relocation table. */
   unsigned triangles;
   bool dirty, with_z;
   struct fb3d_clip_vertex vertices[3 * FB3D_MAX_TRIANGLES];
};

struct us_fence {
   atomic_uint refs;
   bool success;
};

static void us_fail(struct us_context *c, const char *why)
{
   if (!c->screen->failed)
      fprintf(stderr, "Usherb Mesa %s rejected %s\n", US_TRANSPORT, why);
   c->screen->failed = true;
}

void usherb_reject_program(struct svga_winsys_context *wc);

void usherb_reject_program(struct svga_winsys_context *wc)
{
   us_fail((void *)wc, "unsupported shader or vertex path");
}

static struct us_storage *us_alloc(unsigned bytes, unsigned alignment)
{
   if (!bytes || bytes > 8u * 1024 * 1024 || alignment > 4096)
      return NULL;
   struct us_storage *s = calloc(1, sizeof *s);
   if (!s)
      return NULL;
   if (alignment < 64)
      alignment = 64;
   void *p = NULL;
   if (posix_memalign(&p, alignment, bytes)) {
      free(s);
      return NULL;
   }
   memset(p, 0, bytes);
   s->data = p;
   s->size = bytes;
   atomic_init(&s->refs, 1);
   return s;
}

static struct us_storage *us_hold(struct us_storage *s)
{
   if (s)
      atomic_fetch_add(&s->refs, 1);
   return s;
}

static void us_drop(struct us_storage *s)
{
   if (s && atomic_fetch_sub(&s->refs, 1) == 1) {
      free(s->data);
      free(s);
   }
}

static struct svga_winsys_buffer *us_buf(struct svga_winsys_screen *ws,
                                       unsigned alignment, unsigned usage, unsigned size)
{
   return (void *)us_alloc(size, alignment);
}

static void *us_map(struct svga_winsys_screen *ws, struct svga_winsys_buffer *b,
                    unsigned usage)
{
   struct us_storage *s = (void *)b;
   if (!s)
      return NULL;
   if (((struct us_screen *)ws)->failed && (usage & PIPE_MAP_READ))
      memset(s->data, 0, s->size);
   return s->data;
}

static void us_unmap(struct svga_winsys_screen *ws, struct svga_winsys_buffer *b)
{
}

static void us_free_buf(struct svga_winsys_screen *ws, struct svga_winsys_buffer *b)
{
   us_drop((void *)b);
}

static unsigned us_bpp(SVGA3dSurfaceFormat fmt)
{
   return fmt == SVGA3D_BUFFER || fmt == SVGA3D_ALPHA8 ? 1 : 4;
}

static bool us_possible(struct svga_winsys_screen *ws, SVGA3dSurfaceFormat fmt,
                        SVGA3dSize dim, uint32 layers, uint32 levels, uint32 samples)
{
   if (!dim.width || !dim.height || dim.depth != 1 || layers > 1 || levels > 1 ||
       samples > 1)
      return false;
   if (fmt == SVGA3D_BUFFER)
      return dim.height == 1 && dim.width <= 8u * 1024 * 1024;
   /* Gallium provisions its fallback stipple mask even for solid draws.
    * It is CPU storage only. The draw path still refuses bound textures. */
   if (fmt == SVGA3D_ALPHA8)
      return dim.width == 32 && dim.height == 32;
   if (fmt != SVGA3D_A8R8G8B8 && fmt != SVGA3D_X8R8G8B8 &&
       fmt != SVGA3D_Z_D24S8 && fmt != SVGA3D_Z_D24X8)
      return false;
   return dim.width <= FB3D_MAX_WIDTH && dim.height <= FB3D_MAX_HEIGHT;
}

static struct svga_winsys_surface *
us_surface(struct svga_winsys_screen *ws, SVGA3dSurfaceAllFlags flags,
           SVGA3dSurfaceFormat fmt, unsigned usage, SVGA3dSize dim,
           uint32 layers, uint32 levels, unsigned samples)
{
#ifdef US_TRACE_COMPILED_TEST
   if (us_test_mode("valid"))
      fprintf(stderr, "VGPU9 surface %u %ux%ux%u layers=%u levels=%u samples=%u\n",
              fmt, dim.width, dim.height, dim.depth, layers, levels, samples);
#endif
   if (!us_possible(ws, fmt, dim, layers, levels, samples))
      return NULL;
   unsigned bytes = dim.width * dim.height * us_bpp(fmt);
   struct us_storage *s = us_alloc(bytes, 64);
   if (!s)
      return NULL;
   s->surface = true;
   s->format = fmt;
   s->width = dim.width;
   s->height = dim.height;
   return (void *)s;
}

static void us_reference(struct svga_winsys_screen *ws, struct svga_winsys_surface **dst,
                         struct svga_winsys_surface *src)
{
   struct us_storage *old = (void *)*dst;
   *dst = (void *)us_hold((void *)src);
   us_drop(old);
}

static struct svga_winsys_surface *
us_import(struct svga_winsys_screen *ws, struct winsys_handle *handle, SVGA3dSurfaceFormat *format)
{
   return NULL;
}

static bool us_export(struct svga_winsys_screen *ws, struct svga_winsys_surface *s,
                      unsigned stride, struct winsys_handle *handle)
{
   return false;
}

static bool us_flushed(struct svga_winsys_screen *ws, struct svga_winsys_surface *s)
{
   /* Be conservative when the screen cache tries to recycle a surface. */
   return s && atomic_load(&((struct us_storage *)s)->refs) == 1;
}

static void us_init_surface(struct svga_winsys_screen *ws, struct svga_winsys_surface *s,
                            unsigned bytes, SVGA3dSurfaceAllFlags flags)
{
   struct us_storage *b = (void *)s;
   b->ready = false;
   memset(b->data, 0, b->size);
}

static void us_fence_ref(struct svga_winsys_screen *ws, struct pipe_fence_handle **dst,
                         struct pipe_fence_handle *src)
{
   struct us_fence *old = (void *)*dst, *next = (void *)src;
   if (next)
      atomic_fetch_add(&next->refs, 1);
   *dst = src;
   if (old && atomic_fetch_sub(&old->refs, 1) == 1)
      free(old);
}

static int us_signalled(struct svga_winsys_screen *ws,
                        struct pipe_fence_handle *f, unsigned flags)
{
   return f && !((struct us_fence *)f)->success ? -EIO : 0;
}

static int us_finish(struct svga_winsys_screen *ws, struct pipe_fence_handle *f,
                     uint64_t timeout, unsigned flags)
{
   return us_signalled(ws, f, flags);
}

static int us_fence_fd(struct svga_winsys_screen *ws, struct pipe_fence_handle *f,
                       bool duplicate)
{
   return -1;
}

static void *us_reserve(struct svga_winsys_context *wc, uint32_t bytes, uint32_t refs)
{
   struct us_context *c = (void *)wc;
   if (c->pending || !bytes || (bytes & 3) || bytes > sizeof c->stream - c->used ||
       refs > US_REFS - c->nrefs)
      return NULL;
   c->pending = bytes;
   c->reserved_refs = refs;
   void *p = c->stream + c->used / 4;
   memset(p, 0, bytes);
   return p;
}

static unsigned us_size(struct svga_winsys_context *wc)
{
   return ((struct us_context *)wc)->used;
}

/* Tokens are valid only at the relocation offsets of this batch.
 * Resolve them to private allocations, never a device address. */
static uint32_t us_reloc(struct us_context *c, const void *dst, size_t bytes,
                         struct us_storage *s)
{
   uintptr_t base = (uintptr_t)c->stream + c->used;
   if (!c->reserved_refs || bytes > c->pending ||
       (uintptr_t)dst - base > c->pending - bytes || c->nrefs >= US_REFS) {
      us_fail(c, "relocation bounds");
      return UINT32_MAX;
   }
   --c->reserved_refs;
   if (!s)
      return UINT32_MAX;
   c->refs[c->nrefs] = us_hold(s);
   return ++c->nrefs;
}

static void us_sid(struct svga_winsys_context *wc, uint32 *sid, uint32 *mobid,
                   struct svga_winsys_surface *surface, unsigned flags)
{
   struct us_context *c = (void *)wc;
   if (!sid || mobid) {
      us_fail(c, "guest-backed resource");
      return;
   }
   uint32_t token = us_reloc(c, sid, sizeof *sid, (void *)surface);
   if (!c->screen->failed)
      memcpy(sid, &token, sizeof token);
}

static void us_region(struct svga_winsys_context *wc, struct SVGAGuestPtr *ptr,
                      struct svga_winsys_buffer *buf, uint32 offset, unsigned flags)
{
   struct us_context *c = (void *)wc;
   uint32_t token = us_reloc(c, ptr, sizeof *ptr, (void *)buf);
   if (!c->screen->failed) {
      ptr->gmrId = token;
      ptr->offset = offset;
   }
}

static void us_commit(struct svga_winsys_context *wc)
{
   struct us_context *c = (void *)wc;
#ifdef US_TRACE_COMPILED_TEST
   if (us_test_mode("valid") && c->pending >= 8)
      fprintf(stderr, "VGPU9 queued %u (%u)\n", c->stream[c->used / 4], c->pending);
#endif
   c->used += c->pending;
   c->pending = c->reserved_refs = 0;
}

static struct us_storage *us_lookup(struct us_context *c, uint32_t id, bool surface)
{
   if (!id || id > c->nrefs || c->refs[id-1]->surface != surface)
      return NULL;
   return c->refs[id-1];
}

#include "usherb_shader.h"
#include "usherb_commands.h"

static void us_reset_batch(struct us_context *c)
{
   while (c->nrefs)
      us_drop(c->refs[--c->nrefs]);
   c->used = c->pending = c->reserved_refs = 0;
}

static enum pipe_error us_flush(struct svga_winsys_context *wc,
                                struct pipe_fence_handle **fence)
{
   struct us_context *c = (void *)wc;
   if (c->pending)
      us_fail(c, "unfinished command");
   for (unsigned off = 0; off < c->used && !c->screen->failed;) {
      const uint32_t *p = c->stream + off / 4;
      if (c->used - off < 8 || p[1] > c->used - off - 8 || (p[1] & 3)) {
         us_fail(c, "packet size");
         break;
      }
#ifdef US_TRACE_COMPILED_TEST
      if (us_test_mode("valid")) {
         fprintf(stderr, "VGPU9 packet %u:", p[0]);
         for (unsigned j = 0; j < p[1]/4 && j < 72; ++j)
            fprintf(stderr, " %08x", p[2+j]);
         fputc('\n', stderr);
      }
#endif
      if (!us_command(c, p[0], p + 2, p[1])) {
         fprintf(stderr, "Usherb Mesa command id=%u bytes=%u\n", p[0], p[1]);
         us_fail(c, "VGPU9 packet or state");
         break;
      }
      off += p[1] + 8;
   }
   if (!c->screen->failed && !us_present(c))
      us_fail(c, "final draw");
   us_reset_batch(c);
   if (fence) {
      /* A Gallium flush may cover uploads only. Its synchronous lifetime
       * token is private, never reported as a device fence. */
      struct us_fence *f = calloc(1, sizeof *f);
      if (!f) {
         us_fail(c, "flush allocation");
         *fence = NULL;
         return PIPE_ERROR_OUT_OF_MEMORY;
      }
      atomic_init(&f->refs, 1);
      f->success = !c->screen->failed;
      *fence = (void *)f;
   }
   return c->screen->failed ? PIPE_ERROR_BAD_INPUT : PIPE_OK;
}

static void us_destroy_ctx(struct svga_winsys_context *wc)
{
   struct us_context *c = (void *)wc;
   us_reset_batch(c);
   us_drop(c->color);
   us_drop(c->depth);
   free(c);
}

static struct svga_winsys_context *us_create_ctx(struct svga_winsys_screen *ws)
{
   struct us_context *c = calloc(1, sizeof *c);
   if (!c)
      return NULL;
   c->screen = (void *)ws;
   c->bound[0] = c->bound[1] = UINT32_MAX;
   c->base = (struct svga_winsys_context) {
      .destroy = us_destroy_ctx, .reserve = us_reserve, .get_command_buffer_size = us_size,
      .surface_relocation = us_sid, .region_relocation = us_region,
      .commit = us_commit, .flush = us_flush, .cid = 1, .imported_fence_fd = -1
   };
   return &c->base;
}

static SVGA3dHardwareVersion us_hw(struct svga_winsys_screen *ws)
{
   return ((struct us_screen *)ws)->caps.view.frame.hw_version;
}

static int us_fd(struct svga_winsys_screen *ws)
{
   return -1; /* No DRM descriptor. */
}

static bool us_cap(struct svga_winsys_screen *ws, SVGA3dDevCapIndex index,
                   SVGA3dDevCapResult *result)
{
   const struct fb3d_diagnostics *q = &((struct us_screen *)ws)->caps.diagnostics;
   switch (index) {
   case SVGA3D_DEVCAP_VERTEX_SHADER_VERSION: result->u = q->vs; break;
   case SVGA3D_DEVCAP_FRAGMENT_SHADER_VERSION: result->u = q->ps; break;
   case SVGA3D_DEVCAP_MAX_TEXTURE_WIDTH:
   case SVGA3D_DEVCAP_MAX_TEXTURE_HEIGHT: result->u = 512; break;
   default: return false;
   }
   return true;
}

static void us_destroy(struct svga_winsys_screen *ws)
{
   us_close(((struct us_screen *)ws)->fd);
   free(ws);
}

static void us_stat(struct svga_winsys_screen *ws, enum svga_stats_count count) {}
static void us_push(struct svga_winsys_screen *ws, enum svga_stats_time time,
                    struct svga_winsys_stats_timeframe *frame) {}
static void us_pop(struct svga_winsys_screen *ws) {}
static void us_log(struct svga_winsys_screen *ws, const char *msg) {}

static const char *us_name(struct pipe_screen *screen)
{
   return US_DRIVER;
}

static struct pipe_screen *us_create(struct pipe_loader_device *dev,
                                     const struct pipe_screen_config *config, bool vk)
{
   if (vk)
      return NULL;
   struct us_screen *s = calloc(1, sizeof *s);
   if (!s)
      return NULL;
   s->fd = us_open();
   const struct fb3d_frame *f = &s->caps.view.frame;
   const struct fb3d_diagnostics *d = &s->caps.diagnostics;
   if (s->fd < 0 || us_ioctl(s->fd, USHERB_FB_3D_TEX, &s->caps) || f->fence ||
       d->reason != FB3D_ELIGIBLE || !(f->fifo_caps & SVGA_FIFO_CAP_FENCE) ||
       !(f->caps & SVGA_CAP_3D) || f->hw_version < SVGA3D_HWVERSION_WS8_B1 ||
       f->hw_version == UINT32_MAX ||
       (d->vs != SVGA3DVSVERSION_30 && d->vs != SVGA3DVSVERSION_40) ||
       (d->ps != SVGA3DPSVERSION_30 && d->ps != SVGA3DPSVERSION_40)) {
      if (s->fd >= 0)
         us_close(s->fd);
      free(s);
      fprintf(stderr, "Usherb Mesa %s VGPU9 unavailable\n", US_TRANSPORT);
      return NULL;
   }
   s->base = (struct svga_winsys_screen) {
      .destroy = us_destroy, .get_hw_version = us_hw, .get_fd = us_fd,
      .get_cap = us_cap, .context_create = us_create_ctx,
      .surface_create = us_surface, .surface_can_create = us_possible,
      .surface_from_handle = us_import, .surface_get_handle = us_export,
      .surface_init = us_init_surface, .surface_reference = us_reference,
      .surface_is_flushed = us_flushed, .buffer_create = us_buf,
      .buffer_map = us_map, .buffer_unmap = us_unmap, .buffer_destroy = us_free_buf,
      .fence_reference = us_fence_ref, .fence_signalled = us_signalled,
      .fence_finish = us_finish, .fence_get_fd = us_fence_fd,
      .stats_inc = us_stat, .stats_time_push = us_push, .stats_time_pop = us_pop,
      .host_log = us_log, .device_id = 0x0405
   };
   struct pipe_screen *pipe = svga_screen_create(&s->base);
   if (!pipe) {
      us_destroy(&s->base);
      return NULL;
   }
   pipe->get_name = us_name;
   return pipe;
}

static const struct driOptionDescription *us_options(struct pipe_loader_device *dev,
                                                     unsigned *count)
{
   *count = 0;
   return NULL;
}

struct pipe_screen *usherb_init_screen(struct pipe_loader_device **dev);

struct pipe_screen *usherb_init_screen(struct pipe_loader_device **dev)
{
   static const struct pipe_loader_ops ops = {
      .create_screen = us_create, .get_driconf = us_options,
      .release = pipe_loader_base_release
   };
   static char name[] = "usherb_svga";
   *dev = calloc(1, sizeof **dev);
   if (!*dev)
      return NULL;
   (*dev)->type = PIPE_LOADER_DEVICE_PLATFORM;
   (*dev)->driver_name = name;
   (*dev)->ops = &ops;
   return pipe_loader_create_screen(*dev, false);
}
