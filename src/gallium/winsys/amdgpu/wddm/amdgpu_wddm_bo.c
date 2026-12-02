/*
 * Copyright © 2026 the ps4-uefi authors
 * SPDX-License-Identifier: MIT
 *
 * Buffers on the bc250kmd contract: CreateAllocation2 with a BC2A blob, MapGpuVirtualAddress
 * (dxgkrnl picks the VA inside our heap range), MakeResident on the paging queue, a CPU wait
 * on the paging fence, Lock2 for CPU access (kept mapped). Same sequence as the bc250 path of
 * radv_wddm2_bo.c. Every BO stays resident for its lifetime (VM always valid).
 *
 * Only the D3DKMT function table is used, so tests/host_bo_test.c runs this file on Linux
 * against a fake table.
 */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "amdgpu_wddm_winsys.h"
#include "util/u_math.h"
#include "util/u_memory.h"
#include "util/os_time.h"
#include "frontend/winsys_handle.h"
#include "winsys/wddm2/radv_wddm2_bc250.h"

static inline struct amdgpu_wddm_bo *
wbo(struct pb_buffer_lean *buf)
{
   return amdgpu_wddm_bo(buf);
}

/* Create-level private data that dxgkrnl passes to the KMD with every CreateAllocation;
 * layout and checksum as radv_wddm2_bo.c sends them. */
struct create_alloc_pdata {
   uint32_t adapter_id;
   uint32_t _dw1;
   uint32_t flags; /* 0x80 */
   uint32_t checksum;
   uint32_t reserved[11];
   uint32_t pdata_size;
};

static uint32_t
checksum(const uint32_t *data, size_t dwords)
{
   uint32_t acc[8] = {0};
   for (size_t i = 0; i < dwords; i++)
      acc[i % 8] += (uint32_t)i ^ data[i];
   return acc[0] + acc[1] + acc[2] + acc[3] + acc[4] + acc[5] + acc[6] + acc[7];
}

void
amdgpu_wddm_fill_alloc_blob(struct bc250_alloc_blob *blob, uint64_t size, uint64_t alignment,
                            enum radeon_bo_domain domain, enum radeon_bo_flag flags)
{
   memset(blob, 0, sizeof(*blob));
   blob->magic = BC250_ALLOC_MAGIC;
   blob->version = 2; /* v2: cache intent in gem_flags */
   blob->size = sizeof(*blob);
   blob->alloc_size = size;
   blob->phys_alignment = alignment;
   blob->preferred_heap = (domain & RADEON_DOMAIN_VRAM) ? BC250_HEAP_VRAM : BC250_HEAP_GTT;
   /* AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED / NO_CPU_ACCESS / CPU_GTT_USWC */
   if ((domain & RADEON_DOMAIN_VRAM) && !(flags & RADEON_FLAG_NO_CPU_ACCESS))
      blob->gem_flags |= 1ull << 0;
   if (flags & RADEON_FLAG_NO_CPU_ACCESS)
      blob->gem_flags |= 1ull << 1;
   if (flags & RADEON_FLAG_GTT_WC)
      blob->gem_flags |= 1ull << 2;
   blob->va_size = size;
}

static bool
wait_paging(struct amdgpu_wddm_winsys *ws, uint64_t value)
{
   if (ws->paging_fence_cpu && *(volatile uint64_t *)ws->paging_fence_cpu >= value)
      return true;
   D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMCPU wait = {
      .hDevice = ws->device,
      .ObjectCount = 1,
      .ObjectHandleArray = &ws->paging_fence,
      .FenceValueArray = &value,
   };
   return NT_SUCCESS(ws->kmt.WaitForSynchronizationObjectFromCpu(&wait));
}

static void
bo_unmap_cpu(struct amdgpu_wddm_bo *bo)
{
   if (!bo->map)
      return;
   D3DKMT_UNLOCK2 unlock = {.hDevice = bo->ws->device, .hAllocation = bo->handle};
   bo->ws->kmt.Unlock2(&unlock);
   bo->map = NULL;
}

static void
bo_destroy_now(struct radeon_winsys *rws, struct pb_buffer_lean *buf)
{
   struct amdgpu_wddm_bo *bo = wbo(buf);
   struct amdgpu_wddm_winsys *ws = bo->ws;

   /* radeonsi drops its last reference while the GPU may still use the BO. */
   if (bo->last_fence) {
      amdgpu_wddm_fence_wait(ws, bo->last_fence, OS_TIMEOUT_INFINITE);
      amdgpu_wddm_fence_ref(&bo->last_fence, NULL);
   }
   if (bo->imported) {
      FREE(bo);
      return;
   }
   bo_unmap_cpu(bo);
   if (bo->handle) {
      D3DKMT_EVICT evict = {.hDevice = ws->device, .NumAllocations = 1, .AllocationList = &bo->handle};
      ws->kmt.Evict(&evict);
   }
   if (bo->va) {
      D3DKMT_FREEGPUVIRTUALADDRESS fr = {.hAdapter = ws->adapter, .BaseAddress = bo->va,
                                         .Size = bo->base.size};
      ws->kmt.FreeGpuVirtualAddress(&fr);
   }
   if (bo->handle) {
      D3DKMT_DESTROYALLOCATION2 d = {.hDevice = ws->device, .phAllocationList = &bo->handle,
                                     .AllocationCount = 1};
      ws->kmt.DestroyAllocation2(&d);
   }
   FREE(bo);
}

#define CACHE_MAX_BO_BYTES   (32ull << 20)
#define CACHE_MAX_BYTES      (256ull << 20)
#define CACHE_MAX_AGE_NS     (1000ll * 1000 * 1000)

static bool
bo_idle(struct amdgpu_wddm_bo *bo)
{
   return !bo->last_fence || amdgpu_wddm_fence_wait(bo->ws, bo->last_fence, 0);
}

/* Frees cached BOs that are idle and older than CACHE_MAX_AGE_NS (or all idle ones with
 * everything = true). Called with cache_mtx held. */
static void
cache_trim(struct amdgpu_wddm_winsys *ws, int64_t now, bool everything)
{
   for (unsigned i = 0; i < ws->cache_n;) {
      struct amdgpu_wddm_bo *bo = ws->cache[i];
      if ((everything || now - bo->cached_at > CACHE_MAX_AGE_NS) && bo_idle(bo)) {
         ws->cache[i] = ws->cache[--ws->cache_n];
         ws->cache_bytes -= bo->base.size;
         bo_destroy_now(&ws->base, &bo->base);
      } else {
         i++;
      }
   }
}

static void
bo_destroy(struct radeon_winsys *rws, struct pb_buffer_lean *buf)
{
   struct amdgpu_wddm_bo *bo = wbo(buf);
   struct amdgpu_wddm_winsys *ws = bo->ws;

   if (ws->cache_max && !bo->imported && bo->base.size <= CACHE_MAX_BO_BYTES) {
      const int64_t now = os_time_get_nano();
      simple_mtx_lock(&ws->cache_mtx);
      cache_trim(ws, now, false);
      if (ws->cache_n < ws->cache_max && ws->cache_bytes + bo->base.size <= CACHE_MAX_BYTES) {
         bo->cached_at = now;
         bo->cs_id = 0;
         ws->cache[ws->cache_n++] = bo;
         ws->cache_bytes += bo->base.size;
         simple_mtx_unlock(&ws->cache_mtx);
         return; /* no fence wait: reused only once idle */
      }
      simple_mtx_unlock(&ws->cache_mtx);
   }
   bo_destroy_now(rws, buf);
}

void
amdgpu_wddm_bo_cache_flush(struct amdgpu_wddm_winsys *ws)
{
   if (!ws->cache_max)
      return;
   simple_mtx_lock(&ws->cache_mtx);
   while (ws->cache_n) {
      struct amdgpu_wddm_bo *bo = ws->cache[--ws->cache_n];
      ws->cache_bytes -= bo->base.size;
      bo_destroy_now(&ws->base, &bo->base); /* waits for its fence */
   }
   simple_mtx_unlock(&ws->cache_mtx);
}

static struct pb_buffer_lean *
bo_from_cache(struct amdgpu_wddm_winsys *ws, uint64_t size, unsigned align_log2, enum radeon_bo_domain domain,
              enum radeon_bo_flag flags)
{
   struct amdgpu_wddm_bo *found = NULL;
   simple_mtx_lock(&ws->cache_mtx);
   for (unsigned i = 0; i < ws->cache_n; i++) {
      struct amdgpu_wddm_bo *bo = ws->cache[i];
      if (bo->base.size == size && bo->req_domain == domain && bo->flags == flags &&
          bo->base.alignment_log2 >= align_log2 && bo_idle(bo)) {
         ws->cache[i] = ws->cache[--ws->cache_n];
         ws->cache_bytes -= bo->base.size;
         found = bo;
         break;
      }
   }
   simple_mtx_unlock(&ws->cache_mtx);
   if (!found)
      return NULL;
   amdgpu_wddm_fence_ref(&found->last_fence, NULL);
   pipe_reference_init(&found->base.reference, 1);
   memset(&found->md, 0, sizeof(found->md));
   if ((flags & RADEON_FLAG_CLEAR_VRAM) && found->map)
      memset(found->map, 0, size);
   return &found->base;
}

static struct pb_buffer_lean *
bo_create(struct radeon_winsys *rws, uint64_t size, unsigned alignment,
          enum radeon_bo_domain domain, enum radeon_bo_flag flags)
{
   struct amdgpu_wddm_winsys *ws = amdgpu_wddm_winsys(rws);
   NTSTATUS st;

   if (!size || (flags & (RADEON_FLAG_SPARSE | RADEON_FLAG_ENCRYPTED)))
      return NULL; /* no sparse/TMZ on GFX7 */
   if (!(domain & (RADEON_DOMAIN_VRAM | RADEON_DOMAIN_GTT)))
      return NULL; /* GDS/OA: not on this contract */

   uint64_t align = MAX2(alignment, 4096);
   if ((domain & RADEON_DOMAIN_VRAM) && size >= 0x10000)
      align = MAX2(align, 0x10000);
   size = align64(size, align);
   /* Power-of-two sizes up to 1 MiB, so freed buffers fit the next request (the cache). */
   if (ws->cache_max && size <= (1ull << 20))
      size = util_next_power_of_two64(size);
   const enum radeon_bo_domain req_domain = domain;
   if (ws->cache_max) {
      struct pb_buffer_lean *hit = bo_from_cache(ws, size, util_logbase2(align), domain, flags);
      if (hit) {
         __atomic_fetch_add(&amdgpu_wddm_g_stats.bo_cache_hits, 1, __ATOMIC_RELAXED);
         return hit;
      }
   }

   __atomic_fetch_add(&amdgpu_wddm_g_stats.bo_kernel_creates, 1, __ATOMIC_RELAXED);
   struct amdgpu_wddm_bo *bo = CALLOC_STRUCT(amdgpu_wddm_bo);
   if (!bo)
      return NULL;
   pipe_reference_init(&bo->base.reference, 1);
   bo->base.size = size;
   bo->base.alignment_log2 = util_logbase2(align);
   bo->base.placement = domain;
   bo->ws = ws;
   bo->initial_domain = domain;
   bo->flags = flags;
   bo->req_domain = req_domain;

   /* Mappable VRAM: see the CreateAllocation2 fallback below. */
   bool mappable_vram = (domain & RADEON_DOMAIN_VRAM) && !(flags & RADEON_FLAG_NO_CPU_ACCESS);
   if (mappable_vram && ws->vram_cpu_refused) {
      domain = RADEON_DOMAIN_GTT;
      bo->initial_domain = bo->base.placement = domain;
      mappable_vram = false;
   }
   struct bc250_alloc_blob blob;
   amdgpu_wddm_fill_alloc_blob(&blob, size, align, domain, flags);

   D3DDDI_ALLOCATIONINFO2 info = {
      .pPrivateDriverData = &blob,
      .PrivateDriverDataSize = sizeof(blob),
      .VidPnSourceId = 0xffffffff,
      .Priority = D3DDDI_ALLOCATIONPRIORITY_NORMAL,
   };
   struct create_alloc_pdata cpd = {.flags = 0x80, .pdata_size = sizeof(blob)};
   cpd.checksum = checksum((const uint32_t *)&cpd, sizeof(cpd) / 4);
   D3DKMT_CREATEALLOCATION ca = {
      .hDevice = ws->device,
      .pPrivateDriverData = &cpd,
      .PrivateDriverDataSize = sizeof(cpd),
      .NumAllocations = 1,
      .pAllocationInfo2 = &info,
   };
   /* Same flags as the proven RADV bc250 path. */
   ca.Flags.CreateResource = 1;
   ca.Flags.CreateShared = !(flags & RADEON_FLAG_NO_INTERPROCESS_SHARING);
   ca.Flags.NonSecure = 1;
   st = ws->kmt.CreateAllocation2(&ca);
   if (st == (NTSTATUS)0xC000000D && mappable_vram) {
      /* The ps4gpu KMD (Liverpool) refuses CPU-visible VRAM with STATUS_INVALID_PARAMETER (rsitest
       * on the console, 2026-12-02); GPU-only VRAM and CPU-visible GTT are accepted. CPU reads of
       * Liverpool VRAM run at a few MB/s anyway, so mappable BOs go to GTT from here on. */
      fprintf(stderr, "amdgpu-wddm: CPU-visible VRAM refused by the KMD, mappable BOs use GTT\n");
      ws->vram_cpu_refused = true;
      domain = RADEON_DOMAIN_GTT;
      bo->initial_domain = bo->base.placement = domain;
      amdgpu_wddm_fill_alloc_blob(&blob, size, align, domain, flags);
      st = ws->kmt.CreateAllocation2(&ca);
   }
   if (!NT_SUCCESS(st)) {
      fprintf(stderr, "amdgpu-wddm: CreateAllocation2(%" PRIu64 ", dom %x) failed 0x%x\n", size,
              domain, (unsigned)st);
      FREE(bo);
      return NULL;
   }
   bo->handle = info.hAllocation;

   bool is32 = flags & RADEON_FLAG_32BIT;
   D3DDDI_MAPGPUVIRTUALADDRESS map = {
      .hPagingQueue = ws->paging_queue,
      .MinimumAddress = is32 ? AMDGPU_WDDM_32BIT_HEAP_START : AMDGPU_WDDM_HEAP_START,
      .MaximumAddress = (is32 ? AMDGPU_WDDM_HEAP_START : ws->va_top) - 1,
      .hAllocation = bo->handle,
      .SizeInPages = size / 4096,
   };
   map.Protection.Write = 1;
   st = ws->kmt.MapGpuVirtualAddress(&map);
   if (!NT_SUCCESS(st)) {
      fprintf(stderr, "amdgpu-wddm: MapGpuVirtualAddress failed 0x%x\n", (unsigned)st);
      goto fail;
   }
   bo->va = map.VirtualAddress;
   uint64_t fence = map.PagingFenceValue;

   D3DDDI_MAKERESIDENT mr = {
      .hPagingQueue = ws->paging_queue,
      .NumAllocations = 1,
      .AllocationList = &bo->handle,
   };
   mr.Flags.MustSucceed = 1;
   st = ws->kmt.MakeResident(&mr);
   if (!NT_SUCCESS(st)) {
      fprintf(stderr, "amdgpu-wddm: MakeResident failed 0x%x\n", (unsigned)st);
      goto fail;
   }
   fence = MAX2(fence, mr.PagingFenceValue);
   if (!wait_paging(ws, fence))
      goto fail;

   if (flags & RADEON_FLAG_CLEAR_VRAM) {
      /* CPU clear for now; a GPU clear needs a context (M3). */
      void *p = rws->buffer_map(rws, &bo->base, NULL, PIPE_MAP_WRITE | PIPE_MAP_UNSYNCHRONIZED);
      if (p)
         memset(p, 0, size);
   }
   return &bo->base;

fail:
   bo_destroy(rws, &bo->base);
   return NULL;
}

static void *
bo_map(struct radeon_winsys *rws, struct pb_buffer_lean *buf, struct radeon_cmdbuf *rcs,
       enum pipe_map_flags usage)
{
   struct amdgpu_wddm_bo *bo = wbo(buf);

   if (bo->flags & RADEON_FLAG_NO_CPU_ACCESS)
      return NULL;
   if (!(usage & PIPE_MAP_UNSYNCHRONIZED)) {
      if (rcs && rws->cs_is_buffer_referenced(rcs, buf, RADEON_USAGE_READWRITE)) {
         if (usage & PIPE_MAP_DONTBLOCK)
            return NULL;
         amdgpu_wddm_cs_flush_for_map(rcs);
      }
      if (wbo(buf)->last_fence && !(usage & PIPE_MAP_DONTBLOCK) && !bo_idle(wbo(buf))) {
         const int64_t t0 = os_time_get_nano();
         __atomic_fetch_add(&amdgpu_wddm_g_stats.map_waits, 1, __ATOMIC_RELAXED);
         bool ok = rws->buffer_wait(rws, buf, OS_TIMEOUT_INFINITE, RADEON_USAGE_READWRITE);
         __atomic_fetch_add(&amdgpu_wddm_g_stats.map_wait_us, (uint64_t)(os_time_get_nano() - t0) / 1000,
                            __ATOMIC_RELAXED);
         if (!ok)
            return NULL;
      } else if (!rws->buffer_wait(rws, buf, (usage & PIPE_MAP_DONTBLOCK) ? 0 : OS_TIMEOUT_INFINITE,
                                   RADEON_USAGE_READWRITE)) {
         return NULL;
      }
   }
   if (!bo->map) {
      D3DKMT_LOCK2 lock = {.hDevice = bo->ws->device, .hAllocation = bo->handle};
      if (!NT_SUCCESS(bo->ws->kmt.Lock2(&lock)))
         return NULL;
      bo->map = lock.pData;
   }
   return bo->map;
}

static void
bo_unmap(struct radeon_winsys *rws, struct pb_buffer_lean *buf)
{
   /* Persistent: Lock2 stays until destroy (radeonsi maps the same BOs over and over). */
}

static bool
bo_wait(struct radeon_winsys *rws, struct pb_buffer_lean *buf, uint64_t timeout, unsigned usage)
{
   struct amdgpu_wddm_bo *bo = wbo(buf);
   /* Read/write usage is not tracked separately: any GPU use counts. */
   if (!bo->last_fence)
      return true;
   if (!amdgpu_wddm_fence_wait(bo->ws, bo->last_fence, timeout))
      return false;
   amdgpu_wddm_fence_ref(&bo->last_fence, NULL);
   return true;
}

static void
bo_get_metadata(struct radeon_winsys *rws, struct pb_buffer_lean *buf, struct radeon_bo_metadata *md,
                struct radeon_surf *surf)
{
   *md = wbo(buf)->md;
}

static void
bo_set_metadata(struct radeon_winsys *rws, struct pb_buffer_lean *buf, struct radeon_bo_metadata *md,
                const struct radeon_surf *surf)
{
   wbo(buf)->md = *md;
}

static struct pb_buffer_lean *
bo_from_handle(struct radeon_winsys *rws, struct winsys_handle *whandle, unsigned vm_alignment,
               bool is_prime_linear_buffer)
{
   /* Only the runtime-owned allocations of amdgpu_wddm_public.h. */
   if (whandle->type != WINSYS_HANDLE_TYPE_D3D12_RES || !whandle->com_obj)
      return NULL;
   const struct amdgpu_wddm_import *im = whandle->com_obj;
   /* allocation 0: a surface of another driver in this process, known by its address only (the window bridge's
    * Vulkan frames). Nothing here needs the handle of an imported buffer. */
   if (!im->va || !im->size)
      return NULL;
   struct amdgpu_wddm_bo *bo = CALLOC_STRUCT(amdgpu_wddm_bo);
   if (!bo)
      return NULL;
   pipe_reference_init(&bo->base.reference, 1);
   bo->base.size = im->size;
   bo->base.alignment_log2 = 12;
   bo->base.placement = RADEON_DOMAIN_VRAM;
   bo->ws = amdgpu_wddm_winsys(rws);
   bo->va = im->va;
   bo->handle = im->allocation;
   bo->map = im->cpu;
   bo->initial_domain = RADEON_DOMAIN_VRAM;
   bo->flags = im->cpu ? 0 : RADEON_FLAG_NO_CPU_ACCESS;
   bo->imported = true;
   return &bo->base;
}

static struct pb_buffer_lean *
bo_from_ptr(struct radeon_winsys *rws, void *pointer, uint64_t size, enum radeon_bo_flag flags)
{
   return NULL; /* no userptr on the contract */
}

static bool bo_false(struct pb_buffer_lean *buf) { return false; }
static bool bo_true(struct pb_buffer_lean *buf) { return true; }

static bool
bo_get_handle(struct radeon_winsys *rws, struct pb_buffer_lean *buf, struct winsys_handle *whandle)
{
   return false;
}

static bool
bo_commit(struct radeon_winsys *rws, struct pb_buffer_lean *buf, uint64_t offset, uint64_t size,
          bool commit)
{
   return false;
}

static uint64_t bo_va(struct pb_buffer_lean *buf) { return wbo(buf)->va; }
static unsigned bo_reloc_offset(struct pb_buffer_lean *buf) { return 0; }
static enum radeon_bo_domain bo_domain(struct pb_buffer_lean *buf) { return wbo(buf)->initial_domain; }
static enum radeon_bo_flag bo_flags(struct pb_buffer_lean *buf) { return wbo(buf)->flags; }

uint32_t
amdgpu_wddm_bo_handle(struct pb_buffer_lean *buf)
{
   return wbo(buf)->handle;
}

void
amdgpu_wddm_bo_init_functions(struct amdgpu_wddm_winsys *ws)
{
   ws->base.buffer_create = bo_create;
   ws->base.buffer_destroy = bo_destroy;
   ws->base.buffer_map = bo_map;
   ws->base.buffer_unmap = bo_unmap;
   ws->base.buffer_wait = bo_wait;
   ws->base.buffer_get_metadata = bo_get_metadata;
   ws->base.buffer_set_metadata = bo_set_metadata;
   ws->base.buffer_from_handle = bo_from_handle;
   ws->base.buffer_from_ptr = bo_from_ptr;
   ws->base.buffer_is_user_ptr = bo_false;
   ws->base.buffer_is_suballocated = bo_false;
   ws->base.buffer_has_vm_always_valid = bo_true;
   ws->base.buffer_get_handle = bo_get_handle;
   ws->base.buffer_commit = bo_commit;
   ws->base.buffer_get_virtual_address = bo_va;
   ws->base.buffer_get_reloc_offset = bo_reloc_offset;
   ws->base.buffer_get_initial_domain = bo_domain;
   ws->base.buffer_get_flags = bo_flags;
}
