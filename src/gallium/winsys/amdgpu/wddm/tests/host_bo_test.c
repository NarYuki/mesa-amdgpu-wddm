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
#include "sid.h"

/* Host link stubs: the debug reference describer (debug builds only). */
void debug_describe_reference(char *buf, const struct pipe_reference *ptr);
void debug_describe_reference(char *buf, const struct pipe_reference *ptr) { buf[0] = 0; }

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

/* ---- contexts, submission, monitored fence ---- */
static struct bc250_context_blob last_ctx_blob;
static struct bc250_submit_blob last_submit;
static D3DKMT_SUBMITCOMMAND last_sc;
static uint32_t last_ib[64];
static uint64_t fence_cell;      /* the monitored fence's CPU-visible value */
static uint64_t last_signal;
static int gpu_hung;             /* 1: signals queue up but the "GPU" never reaches them */
static unsigned submits, ctx_live, sync_live;

static NTSTATUS f_ctx(D3DKMT_CREATECONTEXTVIRTUAL *c)
{
   t("ctx");
   memcpy(&last_ctx_blob, c->pPrivateDriverData, sizeof(last_ctx_blob));
   CHECK(c->PrivateDriverDataSize == 80 && c->NodeOrdinal == 0 && c->hDevice == 0x22);
   c->hContext = 0x500;
   ctx_live++;
   return 0;
}
static NTSTATUS f_ctx_destroy(const D3DKMT_DESTROYCONTEXT *d) { t("ctxfree"); ctx_live--; return 0; }
static NTSTATUS f_sync(D3DKMT_CREATESYNCHRONIZATIONOBJECT2 *c)
{
   t("sync");
   CHECK(c->Info.Type == D3DDDI_MONITORED_FENCE);
   c->hSyncObject = 0x600;
   c->Info.MonitoredFence.FenceValueCPUVirtualAddress = &fence_cell;
   sync_live++;
   return 0;
}
static NTSTATUS f_sync_destroy(const D3DKMT_DESTROYSYNCHRONIZATIONOBJECT *d) { t("syncfree"); sync_live--; return 0; }
static NTSTATUS f_submit(const D3DKMT_SUBMITCOMMAND *sc)
{
   t("submit");
   submits++;
   last_sc = *sc;
   memcpy(&last_submit, sc->pPrivateDriverData, sizeof(last_submit));
   return 0;
}
static NTSTATUS f_signal(const D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMGPU2 *sg)
{
   t("signal");
   CHECK(sg->ObjectCount == 1 && sg->ObjectHandleArray[0] == 0x600 && sg->BroadcastContextArray[0] == 0x500);
   last_signal = sg->MonitoredFenceValueArray[0];
   if (!gpu_hung)
      fence_cell = last_signal;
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
   ws->kmt.CreateContextVirtual = f_ctx;
   ws->kmt.DestroyContext = f_ctx_destroy;
   ws->kmt.CreateSynchronizationObject2 = f_sync;
   ws->kmt.DestroySynchronizationObject = f_sync_destroy;
   ws->kmt.SubmitCommand = f_submit;
   ws->kmt.SignalSynchronizationObjectFromGpu2 = f_signal;
   ws->info.ip[AMD_IP_GFX].ib_pad_dw_mask = 7;
   ws->adapter = 0x11;
   ws->device = 0x22;
   ws->paging_queue = 0x33;
   ws->paging_fence = 0x77;
   ws->va_top = AMDGPU_WDDM_GFX6_VM_TOP;
   ws->info.gfx_level = GFX7;
   amdgpu_wddm_bo_init_functions(ws);
   amdgpu_wddm_cs_init_functions(ws);
   return ws;
}

static unsigned flush_cb_calls;
static struct radeon_cmdbuf *flush_cb_cs;
static struct radeon_winsys *flush_cb_ws;
static void
flush_cb(void *ctx, unsigned flags, struct pipe_fence_handle **fence)
{
   flush_cb_calls++;
   flush_cb_ws->cs_flush(flush_cb_cs, flags, fence);
}

static void
test_cs(struct amdgpu_wddm_winsys *ws)
{
   struct radeon_winsys *rws = &ws->base;
   struct radeon_cmdbuf cs;
   struct pipe_fence_handle *f = NULL, *f2 = NULL;

   /* 12. context: BC2C v2, GFX on node 0, plus a monitored fence */
   trace[0] = 0;
   struct radeon_winsys_ctx *ctx = rws->ctx_create(rws, 0);
   CHECK(ctx && !strcmp(trace, "ctx sync "));
   CHECK(last_ctx_blob.magic == BC250_CONTEXT_MAGIC && last_ctx_blob.version == 2 &&
         last_ctx_blob.size == 80 && last_ctx_blob.ip_type == BC250_IP_GFX && last_ctx_blob.node_ordinal == 0);
   CHECK(!rws->cs_create(&cs, ctx, AMD_IP_COMPUTE, NULL, NULL)); /* GFX only */
   flush_cb_cs = &cs;
   flush_cb_ws = rws;
   CHECK(rws->cs_create(&cs, ctx, AMD_IP_GFX, flush_cb, NULL));
   CHECK(cs.current.max_dw > 1000 && cs.current.cdw == 0);

   /* 13. one IB: padded, copied into a GTT IB BO, BC2S blob, fence signalled after it */
   struct pb_buffer_lean *dst = rws->buffer_create(rws, 4096, 4096, RADEON_DOMAIN_GTT, 0);
   CHECK(dst);
   rws->cs_add_buffer(&cs, dst, RADEON_USAGE_WRITE, RADEON_DOMAIN_GTT);
   CHECK(rws->cs_add_buffer(&cs, dst, RADEON_USAGE_READ, RADEON_DOMAIN_GTT) == 0);
   CHECK(rws->cs_is_buffer_referenced(&cs, dst, RADEON_USAGE_READWRITE));
   radeon_emit(&cs, 0xc0013700);
   radeon_emit(&cs, 0x11111111);
   radeon_emit(&cs, 0x22222222);
   trace[0] = 0;
   CHECK(rws->cs_flush(&cs, 0, &f) == 0 && f);
   CHECK(strstr(trace, "submit signal ") != NULL);
   CHECK(last_submit.magic == BC250_SUBMIT_MAGIC && last_submit.num_ibs == 1 &&
         last_submit.ip_type == BC250_IP_GFX && last_submit.size == 72);
   CHECK(last_submit.ib[0].ib_bytes == 32 && last_sc.CommandLength == 32); /* 3 dw padded to 8 */
   CHECK(last_sc.Commands == last_submit.ib[0].va_start && last_sc.BroadcastContextCount == 1 &&
         last_sc.BroadcastContext[0] == 0x500);
   {
      uint32_t *ib = storage[next_handle & 63]; /* the IB BO is the newest allocation */
      CHECK(ib[0] == 0xc0013700 && ib[2] == 0x22222222 && ib[3] == PKT3(PKT3_NOP, 3, 0));
   }
   CHECK(last_signal == 1 && rws->fence_wait(rws, f, 0));
   CHECK(!rws->cs_is_buffer_referenced(&cs, dst, RADEON_USAGE_READWRITE));
   CHECK(rws->buffer_wait(rws, dst, 0, RADEON_USAGE_READWRITE));
   CHECK(cs.current.cdw == 0);

   /* 14. hung GPU: bounded waits fail instead of blocking, then complete */
   gpu_hung = 1;
   rws->cs_add_buffer(&cs, dst, RADEON_USAGE_WRITE, RADEON_DOMAIN_GTT);
   radeon_emit(&cs, PKT3(PKT3_NOP, 0, 0));
   radeon_emit(&cs, 0);
   CHECK(rws->cs_flush(&cs, 0, &f2) == 0 && f2 && last_signal == 2);
   CHECK(!rws->fence_wait(rws, f2, 0));
   CHECK(!rws->fence_wait(rws, f2, 20 * 1000 * 1000)); /* 20 ms */
   CHECK(!rws->buffer_wait(rws, dst, 0, RADEON_USAGE_READWRITE));
   CHECK(rws->buffer_map(rws, dst, NULL, PIPE_MAP_READ | PIPE_MAP_DONTBLOCK) == NULL);
   CHECK(rws->fence_wait(rws, f, 0)); /* the earlier fence is still done */
   fence_cell = 2;
   gpu_hung = 0;
   CHECK(rws->fence_wait(rws, f2, 1000000) && rws->buffer_wait(rws, dst, 0, RADEON_USAGE_READWRITE));

   /* 15. mapping a BO the CS references flushes it through the driver's callback */
   rws->cs_add_buffer(&cs, dst, RADEON_USAGE_WRITE, RADEON_DOMAIN_GTT);
   radeon_emit(&cs, PKT3(PKT3_NOP, 0, 0));
   radeon_emit(&cs, 0);
   flush_cb_calls = 0;
   CHECK(rws->buffer_map(rws, dst, &cs, PIPE_MAP_READ) != NULL);
   CHECK(flush_cb_calls == 1 && last_signal == 3 && cs.current.cdw == 0);

   /* 16. empty flush: no submit, the last fence stands for it */
   unsigned before = submits;
   rws->fence_reference(rws, &f, NULL);
   CHECK(rws->cs_flush(&cs, 0, &f) == 0 && f && submits == before && rws->fence_wait(rws, f, 0));

   /* 17. deferred fence: not done before its flush, done after */
   struct pipe_fence_handle *nf = rws->cs_get_next_fence(&cs);
   CHECK(nf && !rws->fence_wait(rws, nf, 1000));
   radeon_emit(&cs, PKT3(PKT3_NOP, 0, 0));
   radeon_emit(&cs, 0);
   rws->fence_reference(rws, &f2, NULL);
   CHECK(rws->cs_flush(&cs, 0, &f2) == 0 && f2 == nf && rws->fence_wait(rws, nf, 0));

   /* 18. check_space grows the CPU buffer and refuses beyond the IB_SIZE field */
   CHECK(rws->cs_check_space(&cs, 100000) && cs.current.max_dw >= 100000);
   CHECK(!rws->cs_check_space(&cs, 1u << 20));

   /* teardown: everything released, the context last (fences hold it) */
   rws->fence_reference(rws, &nf, NULL);
   rws->fence_reference(rws, &f, NULL);
   rws->fence_reference(rws, &f2, NULL);
   rws->cs_destroy(&cs);
   rws->buffer_destroy(rws, dst);
   rws->ctx_destroy(ctx);
   CHECK(ctx_live == 0 && sync_live == 0);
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

   /* 19. BO cache: a freed idle BO is reused without a kernel allocation; a busy one is not. */
   simple_mtx_init(&ws->cache_mtx, mtx_plain);
   ws->cache_max = 128;
   b = rws->buffer_create(rws, 3000, 4096, RADEON_DOMAIN_GTT, 0);
   CHECK(b && b->size == 4096);
   trace[0] = 0;
   rws->buffer_destroy(rws, b);
   CHECK(trace[0] == 0); /* cached, nothing freed */
   struct pb_buffer_lean *b2 = rws->buffer_create(rws, 4000, 4096, RADEON_DOMAIN_GTT, 0);
   CHECK(b2 == b && trace[0] == 0); /* reused, no CreateAllocation2 */
   amdgpu_wddm_bo_cache_flush(ws);
   ws->cache_max = 0;
   rws->buffer_destroy(rws, b2);

   test_cs(ws);

   CHECK(live_allocs == 0);
   free(ws);
   printf("host_bo_test: %s (%d failure%s)\n", failures ? "FAIL" : "PASS", failures,
          failures == 1 ? "" : "s");
   return failures ? 1 : 0;
}
