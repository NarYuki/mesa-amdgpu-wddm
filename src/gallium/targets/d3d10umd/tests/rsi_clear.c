/*
 * Copyright © 2026 the ps4-uefi authors
 * SPDX-License-Identifier: MIT
 *
 * First radeonsi jobs on the WDDM winsys, no D3D runtime: a radeonsi screen and pipe_context on
 * the adapter with the BC25 caps blob, then
 *   1. clear_buffer of a 64 KiB buffer, CPU readback;
 *   2. clear_texture of a 64x64 RGBA8 render target, CPU readback.
 * Every GPU wait is bounded (fence_finish 5 s) and a watchdog thread ends the process after
 * 60 s, so a hang prints FAIL instead of freezing.  Usage: rsiclear.exe   (verdict also in
 * rsiclear.txt; exit code 0 on PASS)
 */
#include <windows.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "util/u_inlines.h"
#include "util/box.h"
#include "amdgpu/wddm/amdgpu_wddm_public.h"

#define STEP_TIMEOUT_NS (5ull * 1000 * 1000 * 1000)

static FILE *vlog;
static void
out(const char *fmt, ...)
{
   va_list ap;
   va_start(ap, fmt);
   vprintf(fmt, ap);
   va_end(ap);
   if (vlog) {
      va_start(ap, fmt);
      vfprintf(vlog, fmt, ap);
      va_end(ap);
      fflush(vlog);
   }
   fflush(stdout);
}

static volatile const char *g_step = "start";
static DWORD WINAPI
watchdog(void *arg)
{
   Sleep(60 * 1000);
   out("FAIL watchdog: no progress in 60 s (step: %s)\nrsiclear: FAIL\n", (const char *)g_step);
   ExitProcess(3);
   return 0;
}

/* Flushes and waits, bounded. On timeout: FAIL and exit without teardown. */
static void
finish(struct pipe_screen *screen, struct pipe_context *ctx, const char *what)
{
   struct pipe_fence_handle *f = NULL;
   LARGE_INTEGER t0, t1, fq;
   g_step = what;
   QueryPerformanceCounter(&t0);
   ctx->flush(ctx, &f, 0);
   if (!f || !screen->fence_finish(screen, NULL, f, STEP_TIMEOUT_NS)) {
      out("FAIL %s: fence not signalled in 5 s (GPU hang or lost submit)\nrsiclear: FAIL\n", what);
      ExitProcess(1);
   }
   screen->fence_reference(screen, &f, NULL);
   QueryPerformanceCounter(&t1);
   QueryPerformanceFrequency(&fq);
   out("  %s: done in %lld us\n", what, (long long)((t1.QuadPart - t0.QuadPart) * 1000000 / fq.QuadPart));
}

int
main(void)
{
   unsigned fails = 0;
   vlog = fopen("rsiclear.txt", "w");
   CreateThread(NULL, 0, watchdog, NULL, 0, NULL);

   g_step = "screen";
   struct amdgpu_wddm_adapter adapter = {0};
   struct pipe_screen *screen = radeonsi_screen_create_wddm(&adapter, NULL);
   if (!screen) {
      out("FAIL radeonsi screen creation\nrsiclear: FAIL\n");
      return 1;
   }
   out("screen: %s / %s\n", screen->get_name(screen), screen->get_vendor(screen));

   g_step = "context";
   struct pipe_context *ctx = screen->context_create(screen, NULL, 0);
   if (!ctx) {
      out("FAIL context creation\nrsiclear: FAIL\n");
      return 1;
   }

   /* 1. clear_buffer */
   g_step = "buffer";
   const unsigned bsize = 65536;
   struct pipe_resource *buf = pipe_buffer_create(screen, PIPE_BIND_SHADER_BUFFER, PIPE_USAGE_DEFAULT, bsize);
   if (!buf) {
      out("FAIL buffer creation\n");
      fails++;
   } else {
      uint32_t value = 0x12345678;
      ctx->clear_buffer(ctx, buf, 0, bsize, &value, 4);
      finish(screen, ctx, "clear_buffer");
      uint32_t *data = malloc(bsize);
      pipe_buffer_read(ctx, buf, 0, bsize, data);
      for (unsigned i = 0; i < bsize / 4; i++)
         if (data[i] != value) {
            out("FAIL clear_buffer: dw %u = 0x%08x\n", i, data[i]);
            fails++;
            break;
         }
      free(data);
      pipe_resource_reference(&buf, NULL);
   }

   /* 2. clear_texture of a render target */
   g_step = "texture";
   struct pipe_resource templ = {
      .target = PIPE_TEXTURE_2D,
      .format = PIPE_FORMAT_R8G8B8A8_UNORM,
      .width0 = 64, .height0 = 64, .depth0 = 1, .array_size = 1,
      .bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW,
      .usage = PIPE_USAGE_DEFAULT,
   };
   struct pipe_resource *tex = screen->resource_create(screen, &templ);
   if (!tex) {
      out("FAIL texture creation\n");
      fails++;
   } else {
      const uint8_t rgba[4] = {0x20, 0x40, 0x80, 0xff};
      struct pipe_box box;
      u_box_2d(0, 0, 64, 64, &box);
      ctx->clear_texture(ctx, tex, 0, &box, rgba);
      finish(screen, ctx, "clear_texture");
      struct pipe_transfer *xfer = NULL;
      g_step = "texture map";
      const uint8_t *map = ctx->texture_map(ctx, tex, 0, PIPE_MAP_READ, &box, &xfer);
      if (!map) {
         out("FAIL texture map\n");
         fails++;
      } else {
         for (unsigned y = 0; y < 64 && !fails; y++)
            for (unsigned x = 0; x < 64; x++)
               if (memcmp(map + y * xfer->stride + x * 4, rgba, 4)) {
                  const uint8_t *p = map + y * xfer->stride + x * 4;
                  out("FAIL clear_texture: (%u,%u) = %02x%02x%02x%02x\n", x, y, p[0], p[1], p[2], p[3]);
                  fails++;
                  break;
               }
         ctx->texture_unmap(ctx, xfer);
      }
      pipe_resource_reference(&tex, NULL);
   }

   g_step = "teardown";
   ctx->destroy(ctx);
   screen->destroy(screen);
   out("rsiclear: %s (%u failures)\n", fails ? "FAIL" : "PASS", fails);
   return fails ? 1 : 0;
}
