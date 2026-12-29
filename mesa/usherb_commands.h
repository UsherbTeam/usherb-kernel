/* SPDX-License-Identifier: GPL-2.0-only */
/* Consume the supported VGPU9 protocol locally. These are never FIFO
 * buffers. Mesa supplies only CPU storage and batch-scoped tokens. */

static bool us_present(struct us_context *c);

static bool us_dma(struct us_context *c, const uint32_t *p, unsigned bytes)
{
   SVGA3dCmdSurfaceDMA dma;
   SVGA3dCmdSurfaceDMASuffix suffix;
   const unsigned overhead = sizeof dma + sizeof suffix;
   if (bytes <= overhead || (bytes - overhead) % sizeof(SVGA3dCopyBox))
      return false;
   memcpy(&dma, p, sizeof dma);
   memcpy(&suffix, (const char *)p + bytes - sizeof suffix, sizeof suffix);
   if (suffix.suffixSize != sizeof suffix || dma.host.face || dma.host.mipmap)
      return false;
   struct us_storage *host = us_lookup(c, dma.host.sid, true);
   struct us_storage *guest = us_lookup(c, dma.guest.ptr.gmrId, false);
   bool upload = dma.transfer == SVGA3D_WRITE_HOST_VRAM;
   if (!upload && host == c->color && !us_present(c))
      return false;
   if (!host || !guest || (!upload && dma.transfer != SVGA3D_READ_HOST_VRAM) ||
       dma.guest.ptr.offset > guest->size || (!upload && !host->ready))
      return false;
   unsigned bpp = us_bpp(host->format);
   if (upload && bpp != 1)
      return false;
   unsigned available = guest->size - dma.guest.ptr.offset;
   if (suffix.maximumOffset < available)
      available = suffix.maximumOffset;
   unsigned n = (bytes - overhead) / sizeof(SVGA3dCopyBox);
   for (unsigned i = 0; i < n; ++i) {
      SVGA3dCopyBox box;
      memcpy(&box, (const char *)p + sizeof dma + i * sizeof box, sizeof box);
      if (box.d != 1 || box.z || box.srcz || !box.w || !box.h ||
          box.x > host->width || box.y > host->height ||
          box.w > host->width - box.x || box.h > host->height - box.y)
         return false;
      unsigned pitch = dma.guest.pitch, count = box.w * bpp;
      if ((!pitch && (box.h != 1 || box.srcy)) || (pitch && pitch < count) ||
          box.srcx > available / bpp || box.srcy > available)
         return false;
      uint64_t off = (uint64_t)box.srcy * pitch + box.srcx * bpp;
      if (off > available || count > available - off ||
          (uint64_t)(box.h - 1) * pitch > available - off - count)
         return false;
      for (unsigned y = 0; y < box.h; ++y) {
         unsigned char *h = host->data + ((box.y + y) * host->width + box.x) * bpp;
         unsigned char *g = guest->data + dma.guest.ptr.offset + off + (size_t)y * pitch;
         if (upload)
            memcpy(h, g, count);
         else
            memcpy(g, h, count);
      }
   }
   if (upload)
      host->ready = true;
   return true;
}

static bool us_target(struct us_context *c, const uint32_t *p, unsigned bytes)
{
   SVGA3dCmdSetRenderTarget t;
   if (bytes != sizeof t)
      return false;
   memcpy(&t, p, sizeof t);
   if (t.target.face || t.target.mipmap)
      return false;
   struct us_storage *s = us_lookup(c, t.target.sid, true);
   if (!s && t.target.sid != SVGA3D_INVALID_ID)
      return false;
   struct us_storage **slot;
   if (t.type == SVGA3D_RT_COLOR0) {
      if (s && s->format != SVGA3D_A8R8G8B8 && s->format != SVGA3D_X8R8G8B8)
         return false;
      if (s != c->color) {
         if (!us_present(c))
            return false;
         c->triangles = 0;
         c->cleared = false;
      }
      slot = &c->color;
   } else if (t.type == SVGA3D_RT_DEPTH) {
      if (s && s->format != SVGA3D_Z_D24X8 && s->format != SVGA3D_Z_D24S8)
         return false;
      if (s != c->depth)
         c->depth_cleared = false;
      slot = &c->depth;
   } else {
      return !s && t.type < SVGA3D_RT_MAX;
   }
   us_hold(s);
   us_drop(*slot);
   *slot = s;
   return true;
}

static bool us_full_rect(SVGA3dRect r, const struct us_storage *s)
{
   return s && !r.x && !r.y && r.w == s->width && r.h == s->height;
}

static bool us_clear(struct us_context *c, const uint32_t *p, unsigned bytes)
{
   SVGA3dCmdClear clear;
   SVGA3dRect rect;
   if (bytes != sizeof clear + sizeof rect)
      return false;
   memcpy(&clear, p, sizeof clear);
   memcpy(&rect, (const char *)p + sizeof clear, sizeof rect);
   if (!(clear.clearFlag & SVGA3D_CLEAR_COLOR) ||
       (clear.clearFlag & ~(SVGA3D_CLEAR_COLOR | SVGA3D_CLEAR_DEPTH)) ||
       !us_full_rect(rect, c->color) || (clear.color >> 24) != 255)
      return false;
   c->depth_cleared = (clear.clearFlag & SVGA3D_CLEAR_DEPTH) != 0;
   if (c->depth_cleared && (clear.depth != 1.0f || !us_full_rect(rect, c->depth)))
      return false;
   /* Full clears supersede any unobserved draw on the same target. */
   c->triangles = 0;
   c->dirty = false;
   c->clear = clear.color & 0x00ffffff;
   c->cleared = true;
   c->color->ready = false;
   return true;
}

static bool us_render_state(struct us_context *c, unsigned state, uint32_t value)
{
   switch (state) {
   case SVGA3D_RS_COORDINATETYPE: return value == SVGA3D_COORDINATE_LEFTHANDED;
   case SVGA3D_RS_FRONTWINDING: return value == SVGA3D_FRONTWINDING_CW;
   case SVGA3D_RS_CULLMODE: return value == SVGA3D_FACE_NONE;
   case SVGA3D_RS_FILLMODE: return value == SVGA3D_FILLMODE_FILL;
   case SVGA3D_RS_SHADEMODE: return value == SVGA3D_SHADEMODE_SMOOTH;
   case SVGA3D_RS_OUTPUTGAMMA: return value == 0x3f800000;
   case SVGA3D_RS_STENCILENABLE: case SVGA3D_RS_STENCILENABLE2SIDED:
   case SVGA3D_RS_ALPHATESTENABLE: case SVGA3D_RS_BLENDENABLE:
   case SVGA3D_RS_SCISSORTESTENABLE: case SVGA3D_RS_CLIPPLANEENABLE:
      return value == 0;
   case SVGA3D_RS_DEPTHBIAS: case SVGA3D_RS_SLOPESCALEDEPTHBIAS:
      return (value & 0x7fffffffu) == 0;
   case SVGA3D_RS_COLORWRITEENABLE:
   case SVGA3D_RS_ZENABLE: case SVGA3D_RS_ZWRITEENABLE: case SVGA3D_RS_ZFUNC:
      c->render[state] = value;
      return true;
   /* Inert for unblended single-sample triangles with stencil disabled. */
   case SVGA3D_RS_STENCILREF: case SVGA3D_RS_BLENDCOLOR:
   case SVGA3D_RS_MULTISAMPLEANTIALIAS: case SVGA3D_RS_LASTPIXEL:
   case SVGA3D_RS_POINTSIZE: case SVGA3D_RS_POINTSIZEMIN:
   case SVGA3D_RS_POINTSIZEMAX: case SVGA3D_RS_POINTSPRITEENABLE:
      return true;
   default: return false;
   }
}

static bool us_draw(struct us_context *c, const uint32_t *p, unsigned bytes)
{
   SVGA3dCmdDrawPrimitives draw;
   if (bytes < sizeof draw || !c->cleared || !us_full_rect(c->viewport, c->color) ||
       !c->full_z || c->render[SVGA3D_RS_COLORWRITEENABLE] != 15)
      return false;
   if (c->render[SVGA3D_RS_ZENABLE] &&
       (!c->depth_cleared || !us_full_rect(c->viewport, c->depth) ||
        c->render[SVGA3D_RS_ZFUNC] != SVGA3D_CMP_LESSEQUAL ||
        c->render[SVGA3D_RS_ZWRITEENABLE] != 1))
      return false;
   memcpy(&draw, p, sizeof draw);
   unsigned n = draw.numVertexDecls;
   if (!n || n > 16 || !draw.numRanges || draw.numRanges > 256 ||
       bytes != sizeof draw + n * sizeof(SVGA3dVertexDecl) +
                draw.numRanges * sizeof(SVGA3dPrimitiveRange))
      return false;
   SVGA3dVertexDecl decl[16];
   const char *q = (const char *)p + sizeof draw;
   memcpy(decl, q, n * sizeof *decl);
   q += n * sizeof *decl;
   bool with_z = c->render[SVGA3D_RS_ZENABLE] != 0;
   if (c->triangles && with_z != c->with_z) {
      us_fail(c, "mixed depth modes");
      return false;
   }
   unsigned count = c->triangles;
   for (unsigned r = 0; r < draw.numRanges; ++r) {
      SVGA3dPrimitiveRange range;
      memcpy(&range, q + r * sizeof range, sizeof range);
      if (range.primType != SVGA3D_PRIMITIVE_TRIANGLELIST ||
          !range.primitiveCount || range.primitiveCount > FB3D_MAX_TRIANGLES - count)
         return false;
      /* Resolve the VGPU9 index buffer while its batch relocation is
       * pinned. Only the expanded, bounded vertex list reaches Usherb. */
      unsigned width = range.indexWidth, length = 3 * range.primitiveCount;
      const unsigned char *indices = NULL;
      if (range.indexArray.surfaceId != SVGA3D_INVALID_ID) {
         struct us_storage *ib = us_lookup(c, range.indexArray.surfaceId, true);
         uint32_t offset = range.indexArray.offset;
         if (!ib || !ib->ready || ib->format != SVGA3D_BUFFER ||
             (width != 2 && width != 4) || range.indexArray.stride != width ||
             offset > ib->size || length > (ib->size - offset) / width)
            return false;
         indices = ib->data + offset;
#ifdef US_TRACE_COMPILED_TEST
         if (us_test_mode("valid"))
            fprintf(stderr, "VGPU9 indexed width=%u length=%u offset=%u\n",
                    width, length, offset);
#endif
      } else if (width) {
         return false;
      }
      for (unsigned i = 0; i < length; ++i) {
         uint32_t vertex = i;
         if (indices) {
            /* The VGPU9 and x86-64 ABIs are both little endian. */
            vertex = 0;
            memcpy(&vertex, indices + i * width, width);
         }
         if (!us_vertex(c, decl, n, (int64_t)range.indexBias + vertex,
                        &c->vertices[3 * count + i]))
            return false;
      }
      count += range.primitiveCount;
   }

   c->triangles = count;
   c->with_z = with_z;
   c->dirty = true;
   c->color->ready = false;
   return true;
}

/* The kernel renders one bounded list into a new color/depth pair. Collect
 * the complete scene since the last clear, snapshotting each draw with
 * its own bindings and uniforms. A flush without further draws is a no-op.
 * If drawing resumes after a flush, replay only resolved clip vertices,
 * never stale Mesa buffers or old shader constants. */
static bool us_present(struct us_context *c)
{
   if (!c->dirty)
      return true;
   unsigned count = c->triangles;
   struct us_storage *target = c->color;
   if (!target || !count || target->width < 64 || target->height < 64)
      return false;
   struct fb3d_frame_size req = {
      .width = target->width, .height = target->height,
      .frame = {.background = c->clear, .count = count,
                .vertices = (uintptr_t)c->vertices, .pixels = (uintptr_t)target->data}
   };
   memset(target->data, 0, target->size);
   if (us_ioctl(c->screen->fd, USHERB_FB_3D_SIZE, &req) ||
       !req.frame.fence || req.frame.fence == c->screen->last) {
      us_fail(c, "submission or fence");
      return false;
   }
   for (unsigned i = 3; i < target->size; i += 4) {
      if (target->data[i] != 255) {
         us_fail(c, "incomplete readback");
         return false;
      }
   }
   c->screen->last = req.frame.fence;
   target->ready = true;
   c->dirty = false;
   fprintf(stderr, "Usherb Mesa %s submit triangles=%u fence=%u\n",
           US_TRANSPORT, count, req.frame.fence);
   return true;
}

static bool us_command(struct us_context *c, unsigned op, const uint32_t *p, unsigned bytes)
{
   if (op == SVGA_3D_CMD_SURFACE_DMA)
      return us_dma(c, p, bytes);
   if (bytes < 4 || p[0] != c->base.cid)
      return false;
   switch (op) {
   case SVGA_3D_CMD_SETRENDERTARGET:
      return us_target(c, p, bytes);
   case SVGA_3D_CMD_SETVIEWPORT:
      if (bytes != sizeof(SVGA3dCmdSetViewport))
         return false;
      memcpy(&c->viewport, p + 1, sizeof c->viewport);
      return true;
   case SVGA_3D_CMD_SETZRANGE:
      c->full_z = bytes == 12 && !(p[1] & 0x7fffffffu) && p[2] == 0x3f800000u;
      return bytes == 12;
   case SVGA_3D_CMD_SETCLIPPLANE:
      /* svga_context_create starts with SVGA_NEW_ALL. Gallium emits
       * all six zero equations even when user clipping is disabled.
       * Reject every other equation and every enable bit. */
      return bytes == sizeof(SVGA3dCmdSetClipPlane) && p[1] < SVGA3D_MAX_CLIP_PLANES &&
             !((p[2] | p[3] | p[4] | p[5]) & 0x7fffffffu);
   case SVGA_3D_CMD_SETSCISSORRECT:
      /* SCISSORTESTENABLE must stay disabled. */
      return bytes == sizeof(SVGA3dCmdSetScissorRect);
   case SVGA_3D_CMD_SETRENDERSTATE:
      if ((bytes - 4) % 8)
         return false;
      for (unsigned i = 1; i < bytes/4; i += 2)
         if (!us_render_state(c, p[i], p[i+1])) {
            fprintf(stderr, "Usherb Mesa unsupported state %u=%u\n", p[i], p[i+1]);
            return false;
         }
      return true;
   case SVGA_3D_CMD_SETTEXTURESTATE:
      if ((bytes - 4) % 12)
         return false;
      for (unsigned i = 1; i < bytes/4; i += 3)
         if (p[i+1] != SVGA3D_TS_BIND_TEXTURE || p[i+2] != SVGA3D_INVALID_ID)
            return false;
      return true;
   case SVGA_3D_CMD_SHADER_DEFINE: {
      if (bytes <= 12 || bytes - 12 > US_TOKENS * 4 ||
          p[1] >= US_PROGRAMS || p[2] < 1 || p[2] > 2)
         return false;
      struct us_shader *s = &c->shader[p[2]-1][p[1]];
      if (s->words)
         return false;
      s->words = (bytes - 12) / 4;
      memcpy(s->code, p + 3, bytes - 12);
      return true;
   }
   case SVGA_3D_CMD_SHADER_DESTROY:
      if (bytes != 12 || p[1] >= US_PROGRAMS || p[2] < 1 || p[2] > 2)
         return false;
      c->shader[p[2]-1][p[1]].words = 0;
      if (c->bound[p[2]-1] == p[1])
         c->bound[p[2]-1] = UINT32_MAX;
      return true;
   case SVGA_3D_CMD_SET_SHADER:
      if (bytes != 12 || p[1] < 1 || p[1] > 2 ||
          (p[2] != SVGA3D_INVALID_ID && p[2] >= US_PROGRAMS))
         return false;
      c->bound[p[1]-1] = p[2];
      return true;
   case SVGA_3D_CMD_SET_SHADER_CONST:
      if (bytes <= 16 || bytes % 16 || p[2] < 1 || p[2] > 2 ||
          p[3] != SVGA3D_CONST_TYPE_FLOAT || p[1] >= US_CONSTANTS ||
          (bytes - 16)/16 > US_CONSTANTS - p[1])
         return false;
      memcpy(&c->constants[p[2]-1][p[1]], p + 4, bytes - 16);
      return true;
   case SVGA_3D_CMD_CLEAR:
      return us_clear(c, p, bytes);
   case SVGA_3D_CMD_DRAW_PRIMITIVES:
      return us_draw(c, p, bytes);
   default: return false;
   }
}
