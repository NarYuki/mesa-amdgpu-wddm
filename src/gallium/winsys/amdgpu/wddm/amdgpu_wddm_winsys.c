/*
 * Copyright © 2026 the ps4-uefi authors
 * SPDX-License-Identifier: MIT
 *
 * radeon_winsys for radeonsi on a WDDM 2 KMD that speaks the bc250kmd contract (the PS4
 * ps4gpu KMD). Adapter/device setup and radeon_info come from the same caps blob RADV's
 * WDDM2 winsys reads; the blob parser itself is shared (radv_wddm2_caps.c).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "amdgpu_wddm_winsys.h"

#include "ac_surface.h"
#include "ac_linux_drm.h"
#include "util/os_misc.h"
#include "util/u_memory.h"
#include "winsys/wddm2/radv_wddm2_caps.h"

#define CAPS_SIZE RADV_WDDM2_CAPS_SIZE_V3

static NTSTATUS
query_caps(struct amdgpu_wddm_winsys *ws, D3DKMT_HANDLE adapter, uint8_t *blob)
{
   D3DKMT_QUERYADAPTERINFO q = {
      .hAdapter = adapter,
      .Type = KMTQAITYPE_UMDRIVERPRIVATE,
      .pPrivateDriverData = blob,
      .PrivateDriverDataSize = CAPS_SIZE,
   };
   return ws->kmt.QueryAdapterInfo(&q);
}

static bool
is_ours(const uint8_t *blob)
{
   uint32_t magic, version;
   memcpy(&magic, blob, 4);
   memcpy(&version, blob + 4, 4);
   return magic == 0x35324342u /* BC25 */ && version >= 3;
}

/* Opens ws->adapter (by LUID, or the first adapter with our caps blob) and fills blob. */
static bool
open_adapter(struct amdgpu_wddm_winsys *ws, uint64_t luid, uint8_t *blob)
{
   if (luid) {
      D3DKMT_OPENADAPTERFROMLUID open = {0};
      memcpy(&open.AdapterLuid, &luid, sizeof(luid));
      if (!NT_SUCCESS(ws->kmt.OpenAdapterFromLuid(&open)))
         return false;
      ws->adapter = open.hAdapter;
      ws->luid = open.AdapterLuid;
      if (NT_SUCCESS(query_caps(ws, ws->adapter, blob)) && is_ours(blob))
         return true;
      D3DKMT_CLOSEADAPTER close = {.hAdapter = ws->adapter};
      ws->kmt.CloseAdapter(&close);
      ws->adapter = 0;
      return false;
   }

   D3DKMT_ADAPTERINFO infos[16];
   D3DKMT_ENUMADAPTERS2 en = {.NumAdapters = 16, .pAdapters = infos};
   if (!NT_SUCCESS(ws->kmt.EnumAdapters2(&en)))
      return false;

   bool found = false;
   for (unsigned i = 0; i < en.NumAdapters; i++) {
      if (!found && NT_SUCCESS(query_caps(ws, infos[i].hAdapter, blob)) && is_ours(blob)) {
         ws->adapter = infos[i].hAdapter;
         ws->luid = infos[i].AdapterLuid;
         found = true;
         continue;
      }
      D3DKMT_CLOSEADAPTER close = {.hAdapter = infos[i].hAdapter};
      ws->kmt.CloseAdapter(&close);
   }
   return found;
}

static void
amdgpu_wddm_winsys_destroy(struct radeon_winsys *rws)
{
   struct amdgpu_wddm_winsys *ws = amdgpu_wddm_winsys(rws);

   amdgpu_wddm_bo_cache_flush(ws);
   if (ws->addrlib)
      ac_addrlib_destroy(ws->addrlib);
   if (ws->paging_queue) {
      D3DDDI_DESTROYPAGINGQUEUE p = {.hPagingQueue = ws->paging_queue};
      ws->kmt.DestroyPagingQueue(&p);
   }
   if (ws->device) {
      D3DKMT_DESTROYDEVICE d = {.hDevice = ws->device};
      ws->kmt.DestroyDevice(&d);
   }
   if (ws->adapter) {
      D3DKMT_CLOSEADAPTER c = {.hAdapter = ws->adapter};
      ws->kmt.CloseAdapter(&c);
   }
   FREE(ws);
}

/* One screen per winsys (no fd-keyed sharing as on Linux): the screen owns the last ref. */
static bool
amdgpu_wddm_winsys_unref(struct radeon_winsys *rws)
{
   struct amdgpu_wddm_winsys *ws = amdgpu_wddm_winsys(rws);
   return pipe_reference(&ws->reference, NULL);
}

static int
amdgpu_wddm_get_fd(struct radeon_winsys *rws)
{
   return -1;
}

static void
amdgpu_wddm_query_info(struct radeon_winsys *rws, struct radeon_info *info)
{
   *info = amdgpu_wddm_winsys(rws)->info;
}

static uint64_t
amdgpu_wddm_query_value(struct radeon_winsys *rws, enum radeon_value_id value)
{
   struct amdgpu_wddm_winsys *ws = amdgpu_wddm_winsys(rws);

   switch (value) {
   case RADEON_VRAM_USAGE:
   case RADEON_GTT_USAGE: {
      D3DKMT_QUERYVIDEOMEMORYINFO q = {
         .hAdapter = ws->adapter,
         .MemorySegmentGroup = value == RADEON_VRAM_USAGE ? D3DKMT_MEMORY_SEGMENT_GROUP_LOCAL
                                                          : D3DKMT_MEMORY_SEGMENT_GROUP_NON_LOCAL,
      };
      return NT_SUCCESS(ws->kmt.QueryVideoMemoryInfo(&q)) ? q.CurrentUsage : 0;
   }
   case RADEON_TIMESTAMP:
      /* TODO(M3): GPU clock counter through the KMD (no AMDGPU_INFO_TIMESTAMP on WDDM). */
      return os_time_get_nano() / 10; /* 100 MHz counter, see CAPS.md */
   default:
      /* Counters (num_bytes_moved, buffer_wait_time, ...) are statistics only. */
      return 0;
   }
}

static bool
amdgpu_wddm_read_registers(struct radeon_winsys *rws, unsigned reg_offset, unsigned num_registers,
                           uint32_t *out)
{
   /* No MMIO read path through the KMD; radeonsi only uses this for debug dumps. */
   return false;
}

static void
amdgpu_wddm_pin_threads_to_L3_cache(struct radeon_winsys *rws, unsigned cpu)
{
}

struct radeon_winsys *
amdgpu_wddm_winsys_create(const struct amdgpu_wddm_adapter *adapter,
                          const struct pipe_screen_config *config,
                          amdgpu_wddm_screen_create_t screen_create, uint64_t debug_flags)
{
   struct amdgpu_wddm_winsys *ws = CALLOC_STRUCT(amdgpu_wddm_winsys);
   uint8_t blob[CAPS_SIZE];
   struct drm_amdgpu_info_device dev;
   struct drm_amdgpu_memory_info mem;

   if (!ws)
      return NULL;
   pipe_reference_init(&ws->reference, 1);

   if (!amdgpu_wddm_kmt_load(&ws->kmt))
      goto fail;
   if (!open_adapter(ws, adapter ? adapter->luid : 0, blob)) {
      fprintf(stderr, "amdgpu-wddm: no adapter with a BC25 caps blob\n");
      goto fail;
   }

   memset(&dev, 0, sizeof(dev));
   memset(&mem, 0, sizeof(mem));
   if (!radv_wddm2_caps_parse(blob, sizeof(blob), false, &ws->info, &dev, &mem, &ws->node_mask)) {
      fprintf(stderr, "amdgpu-wddm: caps blob refused\n");
      goto fail;
   }
   /* GTT: the caps blob's GTT word is 0 on this KMD by design (wddm.c VramPatchCaps: "the winsys
    * must use GETSEGMENTSIZE's SharedSystemMemorySize"), as RADV's fill_gpu_info does. Liverpool is
    * an APU, so ac_fill_memory_info took max_heap_size_kb from that 0 too. */
   if (!ws->info.gart_size_kb) {
      D3DKMT_SEGMENTSIZEINFO seg = {0};
      D3DKMT_QUERYADAPTERINFO q = {.hAdapter = ws->adapter, .Type = KMTQAITYPE_GETSEGMENTSIZE,
                                   .pPrivateDriverData = &seg, .PrivateDriverDataSize = sizeof(seg)};
      if (NT_SUCCESS(ws->kmt.QueryAdapterInfo(&q)))
         ws->info.gart_size_kb = (uint32_t)MIN2(seg.SharedSystemMemorySize / 1024, UINT32_MAX);
      if (!ws->info.has_dedicated_vram)
         ws->info.max_heap_size_kb = ws->info.gart_size_kb;
   }
   ws->info.valid_luid = true;
   memcpy(ws->info.luid, &ws->luid, sizeof(ws->info.luid));
   snprintf(ws->info.marketing_name, sizeof(ws->info.marketing_name), "%s",
            ws->info.family == CHIP_LIVERPOOL ? "AMD Radeon (PS4 Liverpool)" : "AMD BC-250");

   ws->va_top = ws->info.gfx_level >= GFX9 ? AMDGPU_WDDM_GFX9_VM_TOP : AMDGPU_WDDM_GFX6_VM_TOP;


   ws->addrlib = ac_addrlib_create(&ws->info, &ws->max_alignment);
   if (!ws->addrlib)
      goto fail;

   D3DKMT_CREATEDEVICE cd = {.hAdapter = ws->adapter};
   if (!NT_SUCCESS(ws->kmt.CreateDevice(&cd)))
      goto fail;
   ws->device = cd.hDevice;
   /* Paging queue + its monitored fence: MapGpuVirtualAddress / MakeResident complete on it. */
   D3DKMT_CREATEPAGINGQUEUE pq = {.hDevice = ws->device};
   if (!NT_SUCCESS(ws->kmt.CreatePagingQueue(&pq))) {
      fprintf(stderr, "amdgpu-wddm: CreatePagingQueue failed\n");
      goto fail;
   }
   ws->paging_queue = pq.hPagingQueue;
   ws->paging_fence = pq.hSyncObject;
   ws->paging_fence_cpu = (uint64_t *)pq.FenceValueCPUVirtualAddress;

   ws->base.unref = amdgpu_wddm_winsys_unref;
   ws->base.destroy = amdgpu_wddm_winsys_destroy;
   ws->base.get_fd = amdgpu_wddm_get_fd;
   ws->base.query_info = amdgpu_wddm_query_info;
   ws->base.query_value = amdgpu_wddm_query_value;
   ws->base.read_registers = amdgpu_wddm_read_registers;
   ws->base.pin_threads_to_L3_cache = amdgpu_wddm_pin_threads_to_L3_cache;
   simple_mtx_init(&ws->cache_mtx, mtx_plain);
   /* A block game replaces hundreds of vertex buffers while it loads chunks:
    * room for them (CACHE_MAX_BYTES bounds the memory). */
   ws->cache_max = 1024; /* AMDGPU_WDDM_NO_BO_CACHE=1 turns it off */
   if (getenv("AMDGPU_WDDM_NO_BO_CACHE"))
      ws->cache_max = 0;
   amdgpu_wddm_bo_init_functions(ws);
   amdgpu_wddm_cs_init_functions(ws);
   amdgpu_wddm_surface_init_functions(ws);

   /* screen_create == NULL: winsys only (tests/rsitest.c). */
   if (screen_create) {
      ws->base.screen = screen_create(&ws->base, config, debug_flags);
      if (!ws->base.screen)
         goto fail;
   }
   return &ws->base;

fail:
   amdgpu_wddm_winsys_destroy(&ws->base);
   return NULL;
}
