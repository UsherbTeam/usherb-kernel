/* SPDX-License-Identifier: GPL-2.0-only */
/* A checked CPU lowering of the short VGPU9 vertex programs emitted by
 * Gallium for this profile. Fragment MOVs only select/reorder varyings:
 * interpolation, depth and rasterization remain device operations. */
struct us_attributes {
   unsigned key[16];
   struct us_vec value[16];
};

struct us_registers {
   struct us_vec input[16], temp[32], constants[US_CONSTANTS];
};

static unsigned us_key(unsigned usage, unsigned index)
{
   return usage < SVGA3D_DECLUSAGE_MAX && index < 16 ? 1 + usage + index * 32 : 0;
}

static const struct us_vec *us_attribute(const struct us_attributes *a, unsigned key)
{
   for (unsigned i = 0; key && i < 16; ++i)
      if (a->key[i] == key)
         return &a->value[i];
   return NULL;
}

static bool us_source(const struct us_registers *r, uint32_t word, struct us_vec *v)
{
   SVGA3dShaderSrcToken s = {.value = word};
   if (!s.reserved0 || s.reserved1 || s.relAddr || s.srcMod > SVGA3DSRCMOD_NEG)
      return false;
   const struct us_vec *src = NULL;
   switch (SVGA3dShaderGetRegType(word)) {
   case SVGA3DREG_INPUT: if (s.num < 16) src = &r->input[s.num]; break;
   case SVGA3DREG_TEMP: if (s.num < 32) src = &r->temp[s.num]; break;
   case SVGA3DREG_CONST: if (s.num < US_CONSTANTS) src = &r->constants[s.num]; break;
   default: return false;
   }
   if (!src)
      return false;
   for (int j = 0; j < 4; ++j) {
      float f = src->f[(s.swizzle >> (2*j)) & 3];
      v->f[j] = s.srcMod == SVGA3DSRCMOD_NEG ? -f : f;
   }
   return true;
}

static bool us_valid_dest(SVGA3dShaderDestToken d)
{
   return d.reserved0 && !d.reserved1 && !d.relAddr && d.mask &&
          !d.dstMod && !d.shfScale;
}

static bool us_run_shader(struct us_context *c, unsigned stage,
                          const struct us_attributes *in, struct us_attributes *out)
{
   if (c->bound[stage] >= US_PROGRAMS)
      return false;
   struct us_shader *prog = &c->shader[stage][c->bound[stage]];
   if (prog->words < 2 || prog->code[0] != (stage ? 0xffff0300u : 0xfffe0300u))
      return false;
   struct us_registers r;
   memcpy(r.constants, c->constants[stage], sizeof r.constants);
   const struct us_vec missing = {{NAN, NAN, NAN, NAN}};
   for (unsigned i = 0; i < 32; ++i)
      r.temp[i] = missing;
   for (unsigned i = 0; i < 16; ++i) {
      r.input[i] = missing;
      out->key[i] = 0;
      out->value[i] = missing;
   }
   for (unsigned at = 1; at < prog->words;) {
      SVGA3dShaderInstToken op = {.value = prog->code[at++]};
      if (op.value == SVGA3DOP_END)
         return at == prog->words;
      if ((op.value & 0xf0ff0000u) || !op.size || op.size > prog->words - at)
         return false;
      const uint32_t *p = prog->code + at;
      at += op.size;
      if (op.op == SVGA3DOP_DCL) {
         if (op.size != 2 || (p[0] & ~0x000f001fu) != 0x80000000u)
            return false;
         SVGA3dShaderDestToken d = {.value = p[1]};
         unsigned key = us_key(p[0] & 31, (p[0] >> 16) & 15);
         if (!key || !us_valid_dest(d) || d.num >= 16)
            return false;
         if (SVGA3dShaderGetRegType(p[1]) == SVGA3DREG_INPUT) {
            const struct us_vec *src = us_attribute(in, key);
            if (!src)
               return false;
            r.input[d.num] = *src;
         } else if (!stage && SVGA3dShaderGetRegType(p[1]) == SVGA3DREG_OUTPUT &&
                    !out->key[d.num] && !us_attribute(out, key)) {
            out->key[d.num] = key;
         } else {
            return false;
         }
         continue;
      }

      SVGA3dShaderDestToken d = {.value = p[0]};
      if (!us_valid_dest(d))
         return false;
      unsigned type = SVGA3dShaderGetRegType(p[0]);
      if (op.op == SVGA3DOP_DEF) {
         if (op.size != 5 || type != SVGA3DREG_CONST || d.num >= US_CONSTANTS ||
             d.mask != 15)
            return false;
         memcpy(r.constants[d.num].f, p + 1, 16);
         continue;
      }
      /* Evaluating an arbitrary fragment shader at vertices would not be
       * equivalent to running it per fragment. Only MOV is linear here. */
      if (stage && op.op != SVGA3DOP_MOV)
         return false;
      unsigned n;
      switch (op.op) {
      case SVGA3DOP_MOV: n = 1; break;
      case SVGA3DOP_ADD: case SVGA3DOP_SUB: case SVGA3DOP_MUL:
      case SVGA3DOP_DP3: case SVGA3DOP_DP4: n = 2; break;
      case SVGA3DOP_MAD: n = 3; break;
      default: return false;
      }
      if (op.size != n + 1)
         return false;
      struct us_vec src[3] = {0};
      for (unsigned k = 0; k < n; ++k)
         if (!us_source(&r, p[1+k], &src[k]))
            return false;
      struct us_vec *dest = NULL;
      if (type == SVGA3DREG_TEMP && d.num < 32)
         dest = &r.temp[d.num];
      if (!stage && type == SVGA3DREG_OUTPUT && d.num < 16 && out->key[d.num])
         dest = &out->value[d.num];
      if (stage && type == SVGA3DREG_COLOROUT && d.num == 0)
         dest = &out->value[0];
      if (!dest)
         return false;
      for (int j = 0; j < 4; j++) {
         if (!(d.mask & (1u << j)))
            continue;
         float a = src[0].f[j], b = src[1].f[j], result = 0;
         switch (op.op) {
         case SVGA3DOP_MOV: result = a; break;
         case SVGA3DOP_ADD: result = a + b; break;
         case SVGA3DOP_SUB: result = a - b; break;
         case SVGA3DOP_MUL: result = a * b; break;
         case SVGA3DOP_MAD: result = a * b + src[2].f[j]; break;
         case SVGA3DOP_DP3:
         case SVGA3DOP_DP4:
            for (int k = 0; k < (op.op == SVGA3DOP_DP3 ? 3 : 4); ++k)
               result += src[0].f[k] * src[1].f[k];
            break;
         default: return false;
         }
         dest->f[j] = result;
      }
   }
   return false;
}

static bool us_vertex(struct us_context *c, const SVGA3dVertexDecl *decl,
                      unsigned count, int64_t index, struct fb3d_clip_vertex *dst)
{
   if (index < 0 || index > UINT32_MAX || count > 16)
      return false;
   struct us_attributes input = {0}, output, pixel;
   for (unsigned i = 0; i < count; ++i) {
      const SVGA3dVertexArrayIdentity id = decl[i].identity;
      const SVGA3dArray a = decl[i].array;
      unsigned key = us_key(id.usage, id.usageIndex);
      if (!key || id.type > SVGA3D_DECLTYPE_FLOAT4 ||
          id.method != SVGA3D_DECLMETHOD_DEFAULT || us_attribute(&input, key))
         return false;
      unsigned bytes = 4 * (1 + id.type);
      uint64_t off = a.offset + (uint64_t)index * a.stride;
      struct us_storage *vbo = us_lookup(c, a.surfaceId, true);
      if (!vbo || vbo->format != SVGA3D_BUFFER || off > vbo->size ||
          bytes > vbo->size - off || !vbo->ready)
         return false;
      input.key[i] = key;
      input.value[i].f[3] = 1;
      memcpy(input.value[i].f, vbo->data + off, bytes);
   }
   if (!us_run_shader(c, 0, &input, &output)) {
      us_fail(c, "vertex shader");
      return false;
   }
   if (!us_run_shader(c, 1, &output, &pixel)) {
      us_fail(c, "fragment shader");
      return false;
   }

   const struct us_vec *pos = us_attribute(&output, us_key(SVGA3D_DECLUSAGE_POSITION, 0));
   if (!pos)
      return false;
   int32_t coord[4];
   for (int j = 0; j < 4; ++j) {
      float f = pos->f[j];
      if (!isfinite(f) || fabsf(f) >= 128)
         return false;
      coord[j] = (int32_t)roundf(f * 65536.0f);
   }
   if (coord[3] <= 0 || coord[2] < 0 || coord[2] > coord[3])
      return false;
   const float *rgba = pixel.value[0].f;
   uint32_t rgb = 0;
   if (rgba[3] != 1)
      return false;
   for (int j = 0; j < 3; ++j) {
      if (!isfinite(rgba[j]) || rgba[j] < 0 || rgba[j] > 1)
         return false;
      rgb = rgb * 256 + (uint32_t)roundf(rgba[j] * 255);
   }
   /* Disabled depth means the last fragment wins. The kernel uses
    * LEQUAL, so give all in-range fragments equal depth in this case. */
   *dst = (struct fb3d_clip_vertex) {
      coord[0], coord[1], c->render[SVGA3D_RS_ZENABLE] ? coord[2] : 0, coord[3], rgb
   };
   return true;
}
