/*
 * Copyright © 2026 the ps4-uefi authors
 * SPDX-License-Identifier: MIT
 *
 * Linux host test of amdgpu_wddm_bo.c against a fake D3DKMT table: blob contents, VA ranges,
 * call order for create / map / destroy, and the failure paths.
 * Build and run: windows/ps4gpu/umd/test/build-rsi-host-test.sh (ps4-uefi).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "amdgpu_wddm_winsys.h"
#include "winsys/wddm2/radv_wddm2_bc250.h"

static int failures;
#define CHECK(c)                                                                                  \
   do {                                                                                           \
      if (!(c)) {                                                                                 \
         fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c);                   \
         failures++;                                                                              \
      }                                                                                           \
   } while (0)

/* ---- fake dxgkrnl ---- */
static char trace[4096];
static struct bc250_alloc_blob last_blob;
static uint32_t last_cpd[16];
static D3DDDI_MAPGPUVIRTUALADDRESS last_map;
static D3DDDI_MAKERESIDENT last_mr;
static uint64_t last_wait_value, last_free_base, last_free_size;
static D3DKMT_HANDLE last_destroyed;
static uint32_t next_handle = 0x40000000;
static uint64_t next_va_32 = 0x100000000ull, next_va = 0x200000000ull, paging_value;
static NTSTATUS fail_create, fail_resident;
static int refuse_cpu_vram; /* the Liverpool KMD: CPU-visible VRAM -> STATUS_INVALID_PARAMETER */
static void *storage[64];
static unsigned live_allocs;

static void t(const char *s) { strncat(trace, s, sizeof(trace) - strlen(trace) - 1); strncat(trace, " ", 2); }

static NTSTATUS f_create(D3DKMT_CREATEALLOCATION *a)
{
   t("create");
   if (fail_create)
      return fail_create;
   {
      const struct bc250_alloc_blob *bl = a->pAllocationInfo2[0].pPrivateDriverData;
      if (refuse_cpu_vram && bl->preferred_heap == BC250_HEAP_VRAM && !(bl->gem_flags & 2))
         return (NTSTATUS)0xC000000D;
   }
   memcpy(&last_blob, a->pAllocationInfo2[0].pPrivateDriverData, sizeof(last_blob));
   memcpy(last_cpd, a->pPrivateDriverData, sizeof(last_cpd));
   CHECK(a->NumAllocations == 1 && a->pAllocationInfo2[0].PrivateDriverDataSize == sizeof(last_blob));
   CHECK(a->PrivateDriverDataSize == 64);
   a->pAllocationInfo2[0].hAllocation = ++next_handle;
   storage[next_handle & 63] = malloc(last_blob.alloc_size);
   memset(storage[next_handle & 63], 0xab, last_blob.alloc_size);
   live_allocs++;
   return 0;
}
static NTSTATUS f_destroy(const D3DKMT_DESTROYALLOCATION2 *d)
{
   t("destroy");
   CHECK(d->AllocationCount == 1);
   last_destroyed = d->phAllocationList[0];
   free(storage[last_destroyed & 63]);
   live_allocs--;
   return 0;
}
static NTSTATUS f_map(D3DDDI_MAPGPUVIRTUALADDRESS *m)
{
   t("map");
   last_map = *m;
   uint64_t *cur = m->MinimumAddress < 0x200000000ull ? &next_va_32 : &next_va;
   m->VirtualAddress = *cur;
   *cur += m->SizeInPages * 4096 + 0x10000;
   m->PagingFenceValue = ++paging_value;
   return 0;
}
static NTSTATUS f_resident(D3DDDI_MAKERESIDENT *r)
{
   t("resident");
   last_mr = *r;
   if (fail_resident)
      return fail_resident;
   r->PagingFenceValue = ++paging_value;
   return 0;
}
static NTSTATUS f_wait(const D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMCPU *w)
{
   t("wait");
   CHECK(w->ObjectCount == 1 && w->ObjectHandleArray[0] == 0x77);
   last_wait_value = w->FenceValueArray[0];
   return 0;
}
static NTSTATUS f_lock(D3DKMT_LOCK2 *l) { t("lock"); l->pData = storage[l->hAllocation & 63]; return 0; }
static NTSTATUS f_unlock(const D3DKMT_UNLOCK2 *l) { t("unlock"); return 0; }
static NTSTATUS f_evict(D3DKMT_EVICT *e) { t("evict"); return 0; }
static NTSTATUS f_free(const D3DKMT_FREEGPUVIRTUALADDRESS *f)
{
   t("free");
   last_free_base = f->BaseAddress;
   last_free_size = f->Size;
   return 0;
}

static struct amdgpu_wddm_winsys *
make_ws(void)
{
   struct amdgpu_wddm_winsys *ws = calloc(1, sizeof(*ws));
   ws->kmt.CreateAllocation2 = f_create;
   ws->kmt.DestroyAllocation2 = f_destroy;
   ws->kmt.MapGpuVirtualAddress = f_map;
   ws->kmt.MakeResident = f_resident;
   ws->kmt.WaitForSynchronizationObjectFromCpu = f_wait;
   ws->kmt.Lock2 = f_lock;
   ws->kmt.Unlock2 = f_unlock;
   ws->kmt.Evict = f_evict;
   ws->kmt.FreeGpuVirtualAddress = f_free;
   ws->adapter = 0x11;
   ws->device = 0x22;
   ws->paging_queue = 0x33;
   ws->paging_fence = 0x77;
   ws->va_top = AMDGPU_WDDM_GFX6_VM_TOP;
   ws->info.gfx_level = GFX7;
   amdgpu_wddm_bo_init_functions(ws);
   return ws;
}

int
main(void)
{
   struct amdgpu_wddm_winsys *ws = make_ws();
   struct radeon_winsys *rws = &ws->base;
   struct pb_buffer_lean *b;

   /* 1. small GTT BO */
   trace[0] = 0;
   b = rws->buffer_create(rws, 100, 256, RADEON_DOMAIN_GTT, RADEON_FLAG_GTT_WC);
   CHECK(b && b->size == 4096);
   CHECK(!strcmp(trace, "create map resident wait "));
   CHECK(last_blob.magic == BC250_ALLOC_MAGIC && last_blob.version == 2 && last_blob.size == 192);
   CHECK(last_blob.preferred_heap == BC250_HEAP_GTT && last_blob.alloc_size == 4096);
   CHECK(last_blob.phys_alignment == 4096 && last_blob.gem_flags == (1ull << 2));
   CHECK(last_blob.flags == 0 && last_blob.requested_va == 0);
   CHECK(last_cpd[2] == 0x80 && last_cpd[15] == 192);
   CHECK(last_map.hPagingQueue == 0x33 && last_map.SizeInPages == 1 && last_map.Protection.Write);
   CHECK(last_map.MinimumAddress == AMDGPU_WDDM_HEAP_START && last_map.MaximumAddress == (1ull << 40) - 1);
   CHECK(last_mr.hPagingQueue == 0x33 && last_mr.Flags.MustSucceed && last_mr.NumAllocations == 1);
   CHECK(last_wait_value == paging_value); /* waits for the later of map / resident */
   uint64_t va = rws->buffer_get_virtual_address(b);
   CHECK(va >= AMDGPU_WDDM_HEAP_START && va < (1ull << 40));
   CHECK(rws->buffer_get_initial_domain(b) == RADEON_DOMAIN_GTT);

   /* 2. map: one Lock2, persistent, writable */
   trace[0] = 0;
   uint32_t *p = rws->buffer_map(rws, b, NULL, PIPE_MAP_WRITE);
   uint32_t *p2 = rws->buffer_map(rws, b, NULL, PIPE_MAP_READ);
   rws->buffer_unmap(rws, b);
   CHECK(p && p == p2 && !strcmp(trace, "lock "));
   p[0] = 0xdeadbeef;
   CHECK(p2[0] == 0xdeadbeef);

   /* 3. destroy order */
   trace[0] = 0;
   uint32_t h = amdgpu_wddm_bo_handle(b);
   rws->buffer_destroy(rws, b);
   CHECK(!strcmp(trace, "unlock evict free destroy "));
   CHECK(last_free_base == va && last_free_size == 4096 && last_destroyed == h);

   /* 4. VRAM 1 MiB: 64 KiB alignment, VRAM heap, CPU access requested */
   b = rws->buffer_create(rws, 1 << 20, 4096, RADEON_DOMAIN_VRAM, 0);
   CHECK(b && last_blob.preferred_heap == BC250_HEAP_VRAM && last_blob.phys_alignment == 0x10000);
   CHECK(last_blob.gem_flags == 1 && last_map.SizeInPages == 256);
   rws->buffer_destroy(rws, b);

   /* 5. 32-bit BO lands in 4..8 GiB */
   b = rws->buffer_create(rws, 8192, 4096, RADEON_DOMAIN_VRAM, RADEON_FLAG_32BIT);
   CHECK(b && last_map.MinimumAddress == AMDGPU_WDDM_32BIT_HEAP_START &&
         last_map.MaximumAddress == AMDGPU_WDDM_HEAP_START - 1);
   CHECK(rws->buffer_get_virtual_address(b) >> 32 == 1);
   rws->buffer_destroy(rws, b);

   /* 6. NO_CPU_ACCESS: not mappable */
   b = rws->buffer_create(rws, 4096, 4096, RADEON_DOMAIN_VRAM, RADEON_FLAG_NO_CPU_ACCESS);
   CHECK(b && last_blob.gem_flags == 2);
   CHECK(rws->buffer_map(rws, b, NULL, PIPE_MAP_READ) == NULL);
   rws->buffer_destroy(rws, b);

   /* 7. CLEAR_VRAM zeroes the BO (fake backing starts as 0xab) */
   b = rws->buffer_create(rws, 4096, 4096, RADEON_DOMAIN_VRAM, RADEON_FLAG_CLEAR_VRAM);
   p = b ? rws->buffer_map(rws, b, NULL, PIPE_MAP_READ) : NULL;
   CHECK(p && p[0] == 0 && p[1023] == 0);
   if (b)
      rws->buffer_destroy(rws, b);

   /* 8. CreateAllocation2 fails: NULL, nothing else called */
   trace[0] = 0;
   fail_create = (NTSTATUS)0xC0000017;
   CHECK(rws->buffer_create(rws, 4096, 4096, RADEON_DOMAIN_GTT, 0) == NULL);
   CHECK(!strcmp(trace, "create "));
   fail_create = 0;

   /* 9. MakeResident fails: VA and allocation are released */
   trace[0] = 0;
   fail_resident = (NTSTATUS)0xC0000017;
   CHECK(rws->buffer_create(rws, 4096, 4096, RADEON_DOMAIN_GTT, 0) == NULL);
   CHECK(!strcmp(trace, "create map resident evict free destroy "));
   fail_resident = 0;

   /* 10. unsupported requests */
   CHECK(rws->buffer_create(rws, 0, 4096, RADEON_DOMAIN_GTT, 0) == NULL);
   CHECK(rws->buffer_create(rws, 4096, 4096, RADEON_DOMAIN_GTT, RADEON_FLAG_SPARSE) == NULL);
   CHECK(rws->buffer_create(rws, 4096, 4096, RADEON_DOMAIN_GDS, 0) == NULL);

   /* 11. KMD refuses CPU-visible VRAM: fall back to GTT once, then go straight to GTT */
   refuse_cpu_vram = 1;
   trace[0] = 0;
   b = rws->buffer_create(rws, 65536, 4096, RADEON_DOMAIN_VRAM, 0);
   CHECK(b && !strcmp(trace, "create create map resident wait "));
   CHECK(b && rws->buffer_get_initial_domain(b) == RADEON_DOMAIN_GTT && last_blob.preferred_heap == BC250_HEAP_GTT);
   CHECK(b && rws->buffer_map(rws, b, NULL, PIPE_MAP_WRITE) != NULL);
   if (b)
      rws->buffer_destroy(rws, b);
   trace[0] = 0;
   b = rws->buffer_create(rws, 4096, 4096, RADEON_DOMAIN_VRAM, RADEON_FLAG_32BIT);
   CHECK(b && !strcmp(trace, "create map resident wait ") && last_blob.preferred_heap == BC250_HEAP_GTT);
   CHECK(b && rws->buffer_get_virtual_address(b) >> 32 == 1);
   if (b)
      rws->buffer_destroy(rws, b);
   b = rws->buffer_create(rws, 4096, 4096, RADEON_DOMAIN_VRAM, RADEON_FLAG_NO_CPU_ACCESS);
   CHECK(b && rws->buffer_get_initial_domain(b) == RADEON_DOMAIN_VRAM && last_blob.preferred_heap == BC250_HEAP_VRAM);
   if (b)
      rws->buffer_destroy(rws, b);
   refuse_cpu_vram = 0;

   CHECK(live_allocs == 0);
   free(ws);
   printf("host_bo_test: %s (%d failure%s)\n", failures ? "FAIL" : "PASS", failures,
          failures == 1 ? "" : "s");
   return failures ? 1 : 0;
}
