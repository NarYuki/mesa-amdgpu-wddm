/*
 * Copyright © 2026 the ps4-uefi authors
 * SPDX-License-Identifier: MIT
 *
 * On-console test of the radeonsi WDDM winsys, without radeonsi or the D3D runtime.
 *   rsitest.exe bo [count]     create/map/write/read/free `count` BOs (default 1000)
 * Prints one line per phase and a final "rsitest bo: PASS|FAIL"; exit code 0 on PASS.
 * The verdict is also written to rsitest_bo.txt next to the working directory.
 */
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "amdgpu_wddm_winsys.h"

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

int
main(int argc, char **argv)
{
   if (argc < 2 || strcmp(argv[1], "bo")) {
      fprintf(stderr, "usage: rsitest bo [count]\n");
      return 2;
   }
   unsigned count = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 0) : 1000;
   vlog = fopen("rsitest_bo.txt", "w");

   struct radeon_winsys *rws = amdgpu_wddm_winsys_create(NULL, NULL, NULL, 0);
   if (!rws) {
      out("rsitest bo: FAIL (no winsys: adapter, caps blob, device or paging queue)\n");
      return 1;
   }
   int r = test_bo(rws, count);
   rws->destroy(rws);
   out("rsitest bo: %s\n", r ? "FAIL" : "PASS");
   if (vlog)
      fclose(vlog);
   return r;
}
