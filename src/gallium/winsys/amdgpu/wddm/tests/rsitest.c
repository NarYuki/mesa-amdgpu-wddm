/*
 * Copyright © 2026 the ps4-uefi authors
 * SPDX-License-Identifier: MIT
 *
 * On-console test of the radeonsi WDDM winsys, without radeonsi or the D3D runtime.
 *   rsitest.exe bo [count]     create/map/write/read/free `count` BOs (default 1000)
 *   rsitest.exe ib [count]     GFX submissions: a NOP IB, one WRITE_DATA IB, then `count`
 *                              (default 100) WRITE_DATA IBs, each checked by CPU readback.
 *                              Every fence wait is bounded (2 s): a GPU hang prints FAIL and
 *                              exits instead of freezing.
 * Prints one line per phase and a final "rsitest bo: PASS|FAIL"; exit code 0 on PASS.
 * The verdict is also written to rsitest_<mode>.txt in the working directory.
 */
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "amdgpu_wddm_winsys.h"
#include "ac_cmdbuf_cp.h"
#include "sid.h"
#include "util/os_time.h"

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

static int
test_bo(struct radeon_winsys *rws, unsigned count)
{
   struct amdgpu_wddm_winsys *ws = amdgpu_wddm_winsys(rws);
   static const struct { enum radeon_bo_domain dom; enum radeon_bo_flag flags; const char *name; } kinds[] = {
      {RADEON_DOMAIN_GTT, RADEON_FLAG_GTT_WC, "gtt-wc"},
      {RADEON_DOMAIN_GTT, 0, "gtt"},
      {RADEON_DOMAIN_VRAM, 0, "vram"},
      {RADEON_DOMAIN_VRAM, RADEON_FLAG_32BIT, "vram-32bit"},
      {RADEON_DOMAIN_VRAM, RADEON_FLAG_NO_CPU_ACCESS, "vram-nocpu"},
   };
   unsigned fails = 0, made = 0, in_gtt = 0;
   struct pb_buffer_lean **live = calloc(64, sizeof(*live));

   out("adapter luid %08x:%08x, %s, gfx_level %u, vram %" PRIu64 " MiB, gtt %" PRIu64 " MiB\n",
       (unsigned)ws->luid.HighPart, (unsigned)ws->luid.LowPart, ws->info.marketing_name,
       ws->info.gfx_level, ws->info.vram_size_kb / 1024, ws->info.gart_size_kb / 1024);

   for (unsigned i = 0; i < count; i++) {
      unsigned k = i % 5;
      uint64_t size = 4096ull << (i % 9); /* 4 KiB .. 1 MiB */
      if (i % 97 == 0)
         size = 16ull << 20;               /* a few 16 MiB */
      struct pb_buffer_lean *b = rws->buffer_create(rws, size, 4096, kinds[k].dom, kinds[k].flags);
      if (!b) {
         out("FAIL create #%u %s %" PRIu64 "\n", i, kinds[k].name, size);
         fails++;
         continue;
      }
      made++;
      if ((kinds[k].dom & RADEON_DOMAIN_VRAM) && rws->buffer_get_initial_domain(b) == RADEON_DOMAIN_GTT)
         in_gtt++;
      uint64_t va = rws->buffer_get_virtual_address(b);
      bool is32 = kinds[k].flags & RADEON_FLAG_32BIT;
      uint64_t lo = is32 ? AMDGPU_WDDM_32BIT_HEAP_START : AMDGPU_WDDM_HEAP_START;
      uint64_t hi = is32 ? AMDGPU_WDDM_HEAP_START : ws->va_top;
      if (va < lo || va + b->size > hi || (va & 4095)) {
         out("FAIL va #%u %s 0x%" PRIx64 " outside [0x%" PRIx64 ", 0x%" PRIx64 ")\n", i,
             kinds[k].name, va, lo, hi);
         fails++;
      }
      if (!(kinds[k].flags & RADEON_FLAG_NO_CPU_ACCESS)) {
         uint32_t *p = rws->buffer_map(rws, b, NULL, PIPE_MAP_WRITE | PIPE_MAP_READ);
         if (!p) {
            out("FAIL map #%u %s\n", i, kinds[k].name);
            fails++;
         } else {
            size_t n = b->size / 4;
            for (size_t j = 0; j < n; j += 1024)
               p[j] = (uint32_t)(i * 2654435761u + j);
            p[n - 1] = i ^ 0x5a5a5a5a;
            for (size_t j = 0; j < n; j += 1024)
               if (p[j] != (uint32_t)(i * 2654435761u + j)) {
                  out("FAIL readback #%u %s dw %zu\n", i, kinds[k].name, j);
                  fails++;
                  break;
               }
            if (p[n - 1] != (i ^ 0x5a5a5a5a))
               fails++;
            rws->buffer_unmap(rws, b);
         }
      }
      /* keep up to 64 alive to exercise interleaved free */
      unsigned slot = i % 64;
      if (live[slot])
         rws->buffer_destroy(rws, live[slot]);
      live[slot] = b;
      if (i % 200 == 199)
         out("  %u BOs, %u failures\n", i + 1, fails);
   }
   for (unsigned s = 0; s < 64; s++)
      if (live[s])
         rws->buffer_destroy(rws, live[s]);
   free(live);
   out("created %u of %u BOs, %u failures; %u VRAM requests placed in GTT (KMD refused CPU-visible VRAM: %s)\n",
       made, count, fails, in_gtt, ws->vram_cpu_refused ? "yes" : "no");
   return fails ? 1 : 0;
}

#define IB_TIMEOUT_NS (2ull * 1000 * 1000 * 1000)

/* Bounded wait; on timeout the process exits without teardown (teardown would wait forever). */
static void
wait_or_die(struct radeon_winsys *rws, struct pipe_fence_handle *f, const char *what)
{
   int64_t t0 = os_time_get_nano();
   if (!f) {
      out("FAIL %s: no fence (submit failed)\nrsitest ib: FAIL\n", what);
      exit(1);
   }
   if (!rws->fence_wait(rws, f, IB_TIMEOUT_NS)) {
      struct amdgpu_wddm_fence *wf = (struct amdgpu_wddm_fence *)f;
      out("FAIL %s: fence %" PRIu64 " not reached in 2 s, observed %" PRIu64 " (GPU hang?)\nrsitest ib: FAIL\n",
          what, wf->value, wf->ctx->sync_cpu ? *wf->ctx->sync_cpu : 0);
      exit(1);
   }
   out("  %s: fence ok in %" PRId64 " us\n", what, (os_time_get_nano() - t0) / 1000);
}

static int
test_ib(struct radeon_winsys *rws, unsigned count)
{
   struct amdgpu_wddm_winsys *ws = amdgpu_wddm_winsys(rws);
   struct radeon_cmdbuf cs;
   struct pipe_fence_handle *f = NULL;
   unsigned fails = 0;

   out("adapter %s, gfx_level %u, ib_pad_dw_mask %u\n", ws->info.marketing_name, ws->info.gfx_level,
       ws->info.ip[AMD_IP_GFX].ib_pad_dw_mask);
   struct radeon_winsys_ctx *ctx = rws->ctx_create(rws, 0);
   if (!ctx || !rws->cs_create(&cs, ctx, AMD_IP_GFX, NULL, NULL)) {
      out("FAIL context/cs creation\n");
      return 1;
   }
   struct pb_buffer_lean *dst = rws->buffer_create(rws, 65536, 4096, RADEON_DOMAIN_GTT, 0);
   uint32_t *map = dst ? rws->buffer_map(rws, dst, NULL, PIPE_MAP_READ | PIPE_MAP_WRITE) : NULL;
   if (!map) {
      out("FAIL destination BO\n");
      return 1;
   }
   memset(map, 0, 65536);
   uint64_t va = rws->buffer_get_virtual_address(dst);

   /* 1. NOP only: the submit and fence path, nothing written */
   radeon_emit(&cs, PKT3(PKT3_NOP, 0, 0));
   radeon_emit(&cs, 0);
   rws->cs_flush(&cs, 0, &f);
   wait_or_die(rws, f, "nop IB");
   rws->fence_reference(rws, &f, NULL);

   /* 2. one WRITE_DATA of 16 dwords */
   uint32_t pattern[16];
   for (unsigned i = 0; i < 16; i++)
      pattern[i] = 0xC0DE0000u | i;
   rws->cs_add_buffer(&cs, dst, RADEON_USAGE_WRITE, RADEON_DOMAIN_GTT);
   ac_emit_cp_write_data(&cs.current, V_371_MICRO_ENGINE, V_371_MEMORY, va, 16, pattern, false);
   rws->cs_flush(&cs, 0, &f);
   wait_or_die(rws, f, "write_data IB");
   rws->fence_reference(rws, &f, NULL);
   for (unsigned i = 0; i < 16; i++)
      if (map[i] != pattern[i]) {
         out("FAIL write_data: dw %u = 0x%08x, expected 0x%08x\n", i, map[i], pattern[i]);
         fails++;
         break;
      }

   /* 3. `count` submits, each writing its own index at its own dword */
   if (count > 4096)
      count = 4096;
   for (unsigned i = 0; i < count; i++) {
      uint32_t v = 0xA5000000u | i;
      rws->cs_add_buffer(&cs, dst, RADEON_USAGE_WRITE, RADEON_DOMAIN_GTT);
      ac_emit_cp_write_data(&cs.current, V_371_MICRO_ENGINE, V_371_MEMORY, va + 4096 + i * 4, 1, &v, false);
      rws->fence_reference(rws, &f, NULL);
      if (rws->cs_flush(&cs, 0, &f)) {
         out("FAIL submit #%u\n", i);
         fails++;
         break;
      }
   }
   wait_or_die(rws, f, "last of the submit series");
   rws->fence_reference(rws, &f, NULL);
   for (unsigned i = 0; i < count; i++)
      if (map[1024 + i] != (0xA5000000u | i)) {
         out("FAIL series: dw %u = 0x%08x\n", i, map[1024 + i]);
         fails++;
         break;
      }
   /* buffer_wait agrees with the fences */
   if (!rws->buffer_wait(rws, dst, 0, RADEON_USAGE_READWRITE)) {
      out("FAIL buffer_wait after the last fence\n");
      fails++;
   }

   rws->cs_destroy(&cs);
   rws->buffer_destroy(rws, dst);
   rws->ctx_destroy(ctx);
   out("%u submits, %u failures\n", count + 2, fails);
   return fails ? 1 : 0;
}

int
main(int argc, char **argv)
{
   bool ib = argc >= 2 && !strcmp(argv[1], "ib");
   if (argc < 2 || (!ib && strcmp(argv[1], "bo"))) {
      fprintf(stderr, "usage: rsitest bo|ib [count]\n");
      return 2;
   }
   unsigned count = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 0) : (ib ? 100 : 1000);
   vlog = fopen(ib ? "rsitest_ib.txt" : "rsitest_bo.txt", "w");
   const char *mode = ib ? "ib" : "bo";

   struct radeon_winsys *rws = amdgpu_wddm_winsys_create(NULL, NULL, NULL, 0);
   if (!rws) {
      out("rsitest %s: FAIL (no winsys: adapter, caps blob, device or paging queue)\n", mode);
      return 1;
   }
   int r = ib ? test_ib(rws, count) : test_bo(rws, count);
   rws->destroy(rws);
   out("rsitest %s: %s\n", mode, r ? "FAIL" : "PASS");
   if (vlog)
      fclose(vlog);
   return r;
}
