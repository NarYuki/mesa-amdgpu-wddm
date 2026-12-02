/**************************************************************************
 *
 * Copyright 2012-2021 VMware, Inc.
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sub license, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT. IN NO EVENT SHALL
 * THE COPYRIGHT HOLDERS, AUTHORS AND/OR ITS SUPPLIERS BE LIABLE FOR ANY CLAIM,
 * DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
 * OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
 * USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial portions
 * of the Software.
 *
 **************************************************************************/

/*
 * Draw.h --
 *    Functions that render 3D primitives.
 */


#include "Draw.h"
#include "State.h"
#include "Shader.h"

#include "Debug.h"
#include "util/box.h"
#include "util/format/u_format.h"

#include "util/u_draw.h"
#include "util/u_memory.h"

static unsigned
ClampedUAdd(unsigned a,
            unsigned b)
{
   unsigned c = a + b;
   if (c < a) {
      return 0xffffffff;
   }
   return c;
}


/* stride is required in order to set the element data */
static void
update_velems(Device *pDevice)
{
   if (!pDevice->velems_changed)
      return;

   if(pDevice->element_layout) {
      struct cso_velems_state *state = &pDevice->element_layout->state;
      for (unsigned i = 0; i < state->count; i++)
         state->velems[i].src_stride = pDevice->vertex_strides[state->velems[i].vertex_buffer_index];
      cso_set_vertex_elements(pDevice->cso, state);
   }

   pDevice->velems_changed = false;
}

/*
 * We have to resolve the stream output state for empty geometry shaders.
 * In particular we've remapped the output indices when translating the
 * shaders so now the register_index variables in the stream output
 * state are incorrect and we need to remap them back to the correct
 * state.
 */
static void
ResolveState(Device *pDevice)
{
   if (pDevice->bound_empty_gs && pDevice->bound_vs &&
       pDevice->bound_vs->state.tokens) {
      Shader *gs = pDevice->bound_empty_gs;
      Shader *vs = pDevice->bound_vs;
      bool remapped = false;
      struct pipe_context *pipe = pDevice->pipe;
      if (!gs->output_resolved) {
         for (unsigned i = 0; i < gs->state.stream_output.num_outputs; ++i) {
            unsigned mapping =
               ShaderFindOutputMapping(vs, gs->state.stream_output.output[i].register_index);
            if (mapping != gs->state.stream_output.output[i].register_index) {
               gs->state.stream_output.output[i].register_index = mapping;
               remapped = true;
            }
         }
         if (remapped) {
            pipe->delete_gs_state(pipe, gs->handle);
            gs->handle = pipe->create_gs_state(pipe, &gs->state);
         }
         gs->output_resolved = true;
      }
      pipe->bind_gs_state(pipe, gs->handle);
   }
#ifdef D3D10UMD_HW_SCREEN
   UpdateConstantBuffer0(pDevice);
   pDevice->stats.draws++;
   if (!pDevice->sharedDirty && pDevice->numSharedTextures) {
      for (unsigned i = 0; i < pDevice->fb.nr_cbufs; i++)
         for (unsigned j = 0; j < pDevice->numSharedTextures; j++)
            if (pDevice->fb.cbufs[i].texture == pDevice->sharedTextures[j])
               pDevice->sharedDirty = TRUE;
   }
#endif
   const BOOL velems_changed = pDevice->velems_changed;
   update_velems(pDevice);

   /* Gallium's set_vertex_buffers takes exactly the bound vertex elements' buffer count
    * (num_vertex_buffers), and drivers size their arrays by their own limit: radeonsi has 16
    * slots, so the old PIPE_MAX_ATTRIBS (32) wrote past them (dwm.exe crashed in
    * si_set_vertex_buffers on the PS4). Re-set the buffers whenever the layout changes too.
    * (c) 2026 the ps4-uefi authors, MIT (this block). */
   if (pDevice->vbuffers_changed || velems_changed) {
      unsigned count = 0;
      if (pDevice->element_layout) {
         const struct cso_velems_state *state = &pDevice->element_layout->state;
         for (unsigned i = 0; i < state->count; i++)
            count = MAX2(count, state->velems[i].vertex_buffer_index + 1u);
      }
      cso_set_vertex_buffers(pDevice->cso, count, pDevice->vertex_buffers);
      pDevice->vbuffers_changed = false;
   }
}


/*
 * Draw diagnostics (only with a D3D10UMD trace): for the first draws of the process, the bound
 * colour target and its centre pixel after the draw, read back through the driver. For the black
 * DWM desktop: do DWM's draws write anything into the surfaces it presents?
 * (c) 2026 the ps4-uefi authors, MIT.
 */
static void
DiagAfterDraw(Device *pDevice, const char *what, unsigned count)
{
   static unsigned draws;
   if (!D3D10UmdTraceActive() || draws >= 40)
      return;
   draws++;
   struct pipe_framebuffer_state *fb = &pDevice->fb;
   struct pipe_resource *t = fb->nr_cbufs ? fb->cbufs[0].texture : NULL;
   uint32_t centre = 0xdeadbeef;
   if (t && t->target == PIPE_TEXTURE_2D) {
      struct pipe_box box;
      u_box_2d(t->width0 / 2, t->height0 / 2, 1, 1, &box);
      struct pipe_transfer *xfer = NULL;
      const void *m = pDevice->pipe->texture_map(pDevice->pipe, t, fb->cbufs[0].level, PIPE_MAP_READ, &box, &xfer);
      if (m) {
         memcpy(&centre, m, 4);
         pDevice->pipe->texture_unmap(pDevice->pipe, xfer);
      }
   }
   DebugPrintf("diag: %s #%u count %u: cbufs %u rt0 %p %ux%u %s, zs %p, centre after %08x\n", what, draws, count,
               fb->nr_cbufs, (void *)t, t ? t->width0 : 0, t ? t->height0 : 0,
               t ? util_format_short_name(t->format) : "-", (void *)fb->zsbuf.texture, centre);
}


/* Instanced draws (Direct2D's batches, XAML text): what is bound. Trace only, first 80. MIT, ps4-uefi. */
static int diag_px[3][4];
static unsigned diag_npx;

/* After an instanced draw: how many pixels of the first instances' rectangles are not zero in the render target. */
static void
DiagInstancedAfter(Device *pDevice, const char *label = "after", bool keep = false)
{
   struct pipe_resource *t = pDevice->fb.nr_cbufs ? pDevice->fb.cbufs[0].texture : NULL;
   if (!diag_npx || !t || t->target != PIPE_TEXTURE_2D) {
      diag_npx = 0;
      return;
   }
   for (unsigned i = 0; i < diag_npx; i++) {
      const int x0 = diag_px[i][0], y0 = diag_px[i][1], x1 = diag_px[i][2], y1 = diag_px[i][3];
      unsigned nonzero = 0, total = 0;
      uint32_t first = 0;
      if (x0 >= 0 && y0 >= 0 && x1 > x0 && y1 > y0 && x1 - x0 <= 64 && y1 - y0 <= 64 && x1 <= (int)t->width0 &&
          y1 <= (int)t->height0) {
         struct pipe_box box;
         struct pipe_transfer *xfer = NULL;
         u_box_2d(x0, y0, x1 - x0, y1 - y0, &box);
         const uint8_t *m = (const uint8_t *)pDevice->pipe->texture_map(pDevice->pipe, t, pDevice->fb.cbufs[0].level,
                                                                        PIPE_MAP_READ, &box, &xfer);
         if (m) {
            for (int y = 0; y < y1 - y0; y++)
               for (int x = 0; x < x1 - x0; x++) {
                  uint32_t v;
                  memcpy(&v, m + (size_t)y * xfer->stride + x * 4, 4);
                  total++;
                  if (v) {
                     nonzero++;
                     if (!first)
                        first = v;
                  }
               }
            pDevice->pipe->texture_unmap(pDevice->pipe, xfer);
         }
      }
      DebugPrintf("diag:   %s: inst %u rect %d,%d-%d,%d: %u of %u pixels not zero (first %08x)\n", label, i, x0, y0, x1, y1,
                  nonzero, total, first);
   }
   if (!keep)
      diag_npx = 0;
}

static void
DiagInstanced(Device *pDevice, const char *what, unsigned count, unsigned instances, unsigned start_instance)
{
   static unsigned n;
   if (!D3D10UmdTraceActive() || n >= 80)
      return;
   n++;
   char buf[1024];
   int o = snprintf(buf, sizeof buf, "diag: %s #%u count %u x %u (start %u):", what, n, count, instances, start_instance);
   for (unsigned i = 0; i < 4; i++) {
      struct pipe_sampler_view *v = pDevice->sampler_views[MESA_SHADER_FRAGMENT][i];
      if (v && v->texture)
         o += snprintf(buf + o, sizeof buf - o, " tex%u %s/%s %ux%u", i, util_format_short_name(v->format),
                       util_format_short_name(v->texture->format), v->texture->width0, v->texture->height0);
   }
   if (pDevice->element_layout) {
      const struct cso_velems_state *st = &pDevice->element_layout->state;
      for (unsigned i = 0; i < st->count && o < 900; i++)
         o += snprintf(buf + o, sizeof buf - o, " ve%u %s vb%u+%u div %u stride %u", i,
                       util_format_short_name((enum pipe_format)st->velems[i].src_format), st->velems[i].vertex_buffer_index,
                       st->velems[i].src_offset, st->velems[i].instance_divisor, st->velems[i].src_stride);
   } else
      o += snprintf(buf + o, sizeof buf - o, " no layout");
   struct pipe_resource *t = pDevice->fb.nr_cbufs ? pDevice->fb.cbufs[0].texture : NULL;
   snprintf(buf + o, sizeof buf - o, " rt %s %ux%u", t ? util_format_short_name(t->format) : "-", t ? t->width0 : 0,
            t ? t->height0 : 0);
   DebugPrintf("%s\n", buf);
   DebugPrintf("diag:   tex0 %p tex1 %p vb0 %p vb1 %p ib %p\n",
               (void *)(pDevice->sampler_views[MESA_SHADER_FRAGMENT][0] ? pDevice->sampler_views[MESA_SHADER_FRAGMENT][0]->texture : NULL),
               (void *)(pDevice->sampler_views[MESA_SHADER_FRAGMENT][1] ? pDevice->sampler_views[MESA_SHADER_FRAGMENT][1]->texture : NULL),
               (void *)pDevice->vertex_buffers[0].buffer.resource, (void *)pDevice->vertex_buffers[1].buffer.resource,
               (void *)pDevice->index_buffer);
   {
      Resource *cb = pDevice->cb0[MESA_SHADER_VERTEX];
      const float *f = cb && cb->cbShadow ? (const float *)cb->cbShadow : NULL;
      DebugPrintf("diag:   vs cb0 %p shadow %p size %u: %g %g %g %g\n", (void *)cb, (void *)f,
                  cb && cb->resource ? cb->resource->width0 : 0, f ? f[0] : 0, f ? f[1] : 0, f ? f[2] : 0, f ? f[3] : 0);
   }
   /* The first instances as Direct2D lays them out (16 bytes: min, max, (row, stride), offset), the coverage
    * bytes at the instance's start and the brush texel at full coverage. */
   if (instances >= 2 && pDevice->element_layout && pDevice->element_layout->state.count == 5) {
      struct pipe_context *pipe = pDevice->pipe;
      struct pipe_vertex_buffer *vb = &pDevice->vertex_buffers[1];
      struct pipe_sampler_view *bv = pDevice->sampler_views[MESA_SHADER_FRAGMENT][0];
      struct pipe_sampler_view *tv = pDevice->sampler_views[MESA_SHADER_FRAGMENT][1];
      struct pipe_transfer *xfer = NULL;
      struct pipe_box box;
      if (!vb->buffer.resource || vb->is_user_buffer)
         return;
      u_box_1d(vb->buffer_offset, MIN2(instances, 3u) * 16, &box);
      const int16_t *m = (const int16_t *)pipe->buffer_map(pipe, vb->buffer.resource, 0,
                                                            PIPE_MAP_READ | PIPE_MAP_UNSYNCHRONIZED, &box, &xfer);
      if (!m)
         return;
      int16_t in[3][8];
      const unsigned ni = MIN2(instances, 3u);
      memcpy(in, m, ni * 16);
      pipe->buffer_unmap(pipe, xfer);
      for (unsigned i = 0; i < ni; i++) {
         const int32_t off = (int32_t)((uint32_t)(uint16_t)in[i][6] | ((uint32_t)(uint16_t)in[i][7] << 16));
         unsigned char cov[8] = {0};
         uint32_t texel = 0xdeadbeef;
         uint32_t row[256] = {0};
         if (bv && bv->texture && off >= 0 && (unsigned)(off >> 3) + 8 <= bv->texture->width0) {
            u_box_1d(off >> 3, 8, &box);
            const void *c = pipe->buffer_map(pipe, bv->texture, 0, PIPE_MAP_READ | PIPE_MAP_UNSYNCHRONIZED, &box, &xfer);
            if (c) {
               memcpy(cov, c, 8);
               pipe->buffer_unmap(pipe, xfer);
            }
         }
         if (tv && tv->texture && in[i][4] >= 0 && (unsigned)in[i][4] < tv->texture->height0) {
            u_box_2d(0, in[i][4], 256, 1, &box);
            const void *t = pipe->texture_map(pipe, tv->texture, 0, PIPE_MAP_READ, &box, &xfer);
            if (t) {
               memcpy(row, t, sizeof row);
               texel = row[255];
               pipe->texture_unmap(pipe, xfer);
            }
         }
         DebugPrintf("diag:   inst %u: %d,%d - %d,%d  a %d b %d  offset %d (vb+%u): coverage %02x %02x %02x %02x %02x %02x %02x %02x, "
                     "brush[a][255] %08x\n", i, in[i][0], in[i][1], in[i][2], in[i][3], in[i][4], in[i][5], off,
                     vb->buffer_offset, cov[0], cov[1], cov[2], cov[3], cov[4], cov[5], cov[6], cov[7], texel);
         diag_px[i][0] = in[i][0], diag_px[i][1] = in[i][1], diag_px[i][2] = in[i][2], diag_px[i][3] = in[i][3];
         diag_npx = i + 1;
         if (i == 0)
            DebugPrintf("diag:   brush row %d: [0] %08x [1] %08x [32] %08x [64] %08x [100] %08x [132] %08x [200] %08x [255] %08x\n",
                        in[i][4], row[0], row[1], row[32], row[64], row[100], row[132], row[200], row[255]);
      }
   }
}


static struct pipe_resource *
create_null_index_buffer(struct pipe_context *ctx, uint num_indices,
                         unsigned *restart_index, unsigned *index_size,
                         unsigned *ib_offset)
{
   unsigned buf_size = num_indices * sizeof(unsigned);
   unsigned *buf = (unsigned*)MALLOC(buf_size);
   struct pipe_resource *ibuf;

   memset(buf, 0, buf_size);

   ibuf = pipe_buffer_create_with_data(ctx,
                                       PIPE_BIND_INDEX_BUFFER,
                                       PIPE_USAGE_IMMUTABLE,
                                       buf_size, buf);
   *index_size = 4;
   *restart_index = 0xffffffff;
   *ib_offset = 0;

   FREE(buf);

   return ibuf;
}

/*
 * ----------------------------------------------------------------------
 *
 * Draw --
 *
 *    The Draw function draws nonindexed primitives.
 *
 * ----------------------------------------------------------------------
 */

void APIENTRY
Draw(D3D10DDI_HDEVICE hDevice,   // IN
     UINT VertexCount,           // IN
     UINT StartVertexLocation)   // IN
{
   LOG_ENTRYPOINT();

   Device *pDevice = CastDevice(hDevice);

   ResolveState(pDevice);

   assert(pDevice->primitive < MESA_PRIM_COUNT);
   util_draw_arrays(pDevice->pipe,
                    pDevice->primitive,
                    StartVertexLocation,
                    VertexCount);
   DiagAfterDraw(pDevice, "Draw", VertexCount);
}


/*
 * ----------------------------------------------------------------------
 *
 * DrawIndexed --
 *
 *    The DrawIndexed function draws indexed primitives.
 *
 * ----------------------------------------------------------------------
 */

void APIENTRY
DrawIndexed(D3D10DDI_HDEVICE hDevice,  // IN
            UINT IndexCount,           // IN
            UINT StartIndexLocation,   // IN
            INT BaseVertexLocation)    // IN
{
   LOG_ENTRYPOINT();

   Device *pDevice = CastDevice(hDevice);
   struct pipe_draw_info info;
   struct pipe_draw_start_count_bias draw;
   struct pipe_resource *null_ib = NULL;
   unsigned restart_index = pDevice->restart_index;
   unsigned index_size = pDevice->index_size;
   unsigned ib_offset = pDevice->ib_offset;

   assert(pDevice->primitive < MESA_PRIM_COUNT);

   /* XXX I don't think draw still needs this? */
   if (!pDevice->index_buffer) {
      null_ib =
         create_null_index_buffer(pDevice->pipe,
                                  StartIndexLocation + IndexCount,
                                  &restart_index, &index_size, &ib_offset);
   }

   ResolveState(pDevice);

   util_draw_init_info(&info);
   info.index_size = index_size;
   info.mode = pDevice->primitive;
   draw.start = ClampedUAdd(StartIndexLocation, ib_offset / index_size);
   draw.count = IndexCount;
   info.index.resource = null_ib ? null_ib : pDevice->index_buffer;
   draw.index_bias = BaseVertexLocation;
   info.primitive_restart = true;
   info.restart_index = restart_index;

   pDevice->pipe->draw_vbo(pDevice->pipe, &info, 0, NULL, &draw, 1);
   DiagAfterDraw(pDevice, "DrawIndexed", IndexCount);

   if (null_ib) {
      pipe_resource_reference(&null_ib, NULL);
   }
}


/*
 * ----------------------------------------------------------------------
 *
 * DrawInstanced --
 *
 *    The DrawInstanced function draws particular instances
 *    of nonindexed primitives.
 *
 * ----------------------------------------------------------------------
 */

void APIENTRY
DrawInstanced(D3D10DDI_HDEVICE hDevice,      // IN
              UINT VertexCountPerInstance,   // IN
              UINT InstanceCount,            // IN
              UINT StartVertexLocation,      // IN
              UINT StartInstanceLocation)    // IN
{
   LOG_ENTRYPOINT();

   Device *pDevice = CastDevice(hDevice);

   if (!InstanceCount) {
      return;
   }

   ResolveState(pDevice);

   assert(pDevice->primitive < MESA_PRIM_COUNT);
   util_draw_arrays_instanced(pDevice->pipe,
                              pDevice->primitive,
                              StartVertexLocation,
                              VertexCountPerInstance,
                              StartInstanceLocation,
                              InstanceCount);
}


/*
 * ----------------------------------------------------------------------
 *
 * DrawIndexedInstanced --
 *
 *    The DrawIndexedInstanced function draws particular
 *    instances of indexed primitives.
 *
 * ----------------------------------------------------------------------
 */

void APIENTRY
DrawIndexedInstanced(D3D10DDI_HDEVICE hDevice,   // IN
                     UINT IndexCountPerInstance, // IN
                     UINT InstanceCount,         // IN
                     UINT StartIndexLocation,    // IN
                     INT BaseVertexLocation,     // IN
                     UINT StartInstanceLocation) // IN
{
   LOG_ENTRYPOINT();

   Device *pDevice = CastDevice(hDevice);
   struct pipe_draw_info info;
   struct pipe_draw_start_count_bias draw;
   struct pipe_resource *null_ib = NULL;
   unsigned restart_index = pDevice->restart_index;
   unsigned index_size = pDevice->index_size;
   unsigned ib_offset = pDevice->ib_offset;

   assert(pDevice->primitive < MESA_PRIM_COUNT);

   if (!InstanceCount) {
      return;
   }

   /* XXX I don't think draw still needs this? */
   if (!pDevice->index_buffer) {
      null_ib =
         create_null_index_buffer(pDevice->pipe,
                                  StartIndexLocation + IndexCountPerInstance,
                                  &restart_index, &index_size, &ib_offset);
   }

   ResolveState(pDevice);

   util_draw_init_info(&info);
   info.index_size = index_size;
   info.mode = pDevice->primitive;
   draw.start = ClampedUAdd(StartIndexLocation, ib_offset / index_size);
   draw.count = IndexCountPerInstance;
   info.index.resource = null_ib ? null_ib : pDevice->index_buffer;
   draw.index_bias = BaseVertexLocation;
   info.start_instance = StartInstanceLocation;
   info.instance_count = InstanceCount;
   DiagInstanced(pDevice, "DrawIndexedInstanced", IndexCountPerInstance, InstanceCount, StartInstanceLocation);
   {
      static unsigned n;
      if (D3D10UmdTraceActive() && InstanceCount >= 2 && n++ < 12) {
         struct pipe_context *pipe = pDevice->pipe;
         struct pipe_transfer *xfer = NULL;
         struct pipe_box box;
         uint8_t idx[24] = {0};
         int16_t corner[8] = {0};
         const unsigned isz = index_size ? index_size : 2;
         if (info.index.resource) {
            u_box_1d(draw.start * isz, 6 * isz, &box);
            const void *m = pipe->buffer_map(pipe, info.index.resource, 0, PIPE_MAP_READ | PIPE_MAP_UNSYNCHRONIZED, &box, &xfer);
            if (m) {
               memcpy(idx, m, 6 * isz);
               pipe->buffer_unmap(pipe, xfer);
            }
         }
         struct pipe_vertex_buffer *vb = &pDevice->vertex_buffers[0];
         if (vb->buffer.resource && !vb->is_user_buffer) {
            u_box_1d(vb->buffer_offset, 16, &box);
            const void *m = pipe->buffer_map(pipe, vb->buffer.resource, 0, PIPE_MAP_READ | PIPE_MAP_UNSYNCHRONIZED, &box, &xfer);
            if (m) {
               memcpy(corner, m, 16);
               pipe->buffer_unmap(pipe, xfer);
            }
         }
         DebugPrintf("diag:   indexed: start %u bias %d index size %u ib offset %u restart %x (given start %u), indices %u %u %u %u %u %u, "
                     "vb0+%u corners %d,%d %d,%d %d,%d %d,%d, primitive %u\n", draw.start, draw.index_bias, index_size, ib_offset,
                     restart_index, StartIndexLocation,
                     isz == 2 ? ((uint16_t *)idx)[0] : ((uint32_t *)idx)[0], isz == 2 ? ((uint16_t *)idx)[1] : ((uint32_t *)idx)[1],
                     isz == 2 ? ((uint16_t *)idx)[2] : ((uint32_t *)idx)[2], isz == 2 ? ((uint16_t *)idx)[3] : ((uint32_t *)idx)[3],
                     isz == 2 ? ((uint16_t *)idx)[4] : ((uint32_t *)idx)[4], isz == 2 ? ((uint16_t *)idx)[5] : ((uint32_t *)idx)[5],
                     vb->buffer_offset, corner[0], corner[1], corner[2], corner[3], corner[4], corner[5], corner[6], corner[7],
                     (unsigned)pDevice->primitive);
      }
   }
   info.primitive_restart = true;
   info.restart_index = restart_index;

   pDevice->pipe->draw_vbo(pDevice->pipe, &info, 0, NULL, &draw, 1);
   DiagInstancedAfter(pDevice);

   if (null_ib) {
      pipe_resource_reference(&null_ib, NULL);
   }
}


/*
 * ----------------------------------------------------------------------
 *
 * DrawAuto --
 *
 *    The DrawAuto function works similarly to the Draw function,
 *    except DrawAuto is used for the special case where vertex
 *    data is written through the stream-output unit and then
 *    recycled as a vertex buffer. The driver determines the number
 *    of primitives, in part, by how much data was written to the
 *    buffer through stream output.
 *
 * ----------------------------------------------------------------------
 */

void APIENTRY
DrawAuto(D3D10DDI_HDEVICE hDevice)  // IN
{
   LOG_ENTRYPOINT();

   Device *pDevice = CastDevice(hDevice);
   struct pipe_draw_info info;
   struct pipe_draw_indirect_info indirect;


   if (!pDevice->draw_so_target) {
      LOG_UNSUPPORTED("DrawAuto without a set source buffer!");
      return;
   }

   assert(pDevice->primitive < MESA_PRIM_COUNT);

   ResolveState(pDevice);

   util_draw_init_info(&info);
   info.mode = pDevice->primitive;
   memset(&indirect, 0, sizeof indirect);
   indirect.count_from_stream_output = pDevice->draw_so_target;

   pDevice->pipe->draw_vbo(pDevice->pipe, &info, 0, &indirect, NULL, 1);
}
