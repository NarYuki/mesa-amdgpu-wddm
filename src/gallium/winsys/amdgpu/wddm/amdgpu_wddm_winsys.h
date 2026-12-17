/*
 * Copyright © 2026 the ps4-uefi authors
 * SPDX-License-Identifier: MIT
 */
#ifndef AMDGPU_WDDM_WINSYS_H
#define AMDGPU_WDDM_WINSYS_H

#include "winsys/radeon_winsys.h"
#include "util/simple_mtx.h"

#include "amdgpu_wddm_public.h"
#include "amdgpu_wddm_kmt.h"

struct ac_addrlib;

/* VA layout, identical to the RADV WDDM2 winsys on GFX6-8 (radv_wddm2_bo.h) so both UMDs
 * agree with the KMD's 40-bit VM: 32-bit heap 4-8 GiB (address32_hi = 1), general heap from
 * 8 GiB to the VM top. dxgkrnl picks the address inside the range (MapGpuVirtualAddress). */
#define AMDGPU_WDDM_32BIT_HEAP_START 0x0000000100000000ull
#define AMDGPU_WDDM_HEAP_START       0x0000000200000000ull
#define AMDGPU_WDDM_GFX6_VM_TOP      (1ull << 40)
#define AMDGPU_WDDM_GFX9_VM_TOP      (1ull << 45)

struct amdgpu_wddm_winsys {
   struct radeon_winsys base;
   struct pipe_reference reference;

   struct radeon_info info;
   struct ac_addrlib *addrlib;
   uint64_t max_alignment;
   uint32_t node_mask;

   struct amdgpu_wddm_kmt kmt;
   LUID luid;
   D3DKMT_HANDLE adapter;
   D3DKMT_HANDLE device;
   D3DKMT_HANDLE paging_queue;
   D3DKMT_HANDLE paging_fence;
   uint64_t *paging_fence_cpu;

   uint64_t va_top; /* end of the general heap */

   /* Freed BOs kept for reuse (amdgpu_wddm_bo.c): radeonsi reallocates a buffer on every
    * DISCARD map of a busy buffer, and a kernel allocation + VA map + residency wait per discard,
    * plus a CPU wait for the old BO's fence, made D3D (DWM) crawl. Off when cache_max is 0. */
   simple_mtx_t cache_mtx;
   struct amdgpu_wddm_bo *cache[1024];
   unsigned cache_n, cache_max;
   uint64_t cache_bytes;
   bool vram_cpu_refused; /* KMD refused CPU-visible VRAM once: mappable BOs go to GTT */
};

static inline struct amdgpu_wddm_winsys *
amdgpu_wddm_winsys(struct radeon_winsys *ws)
{
   return (struct amdgpu_wddm_winsys *)ws;
}

/* A pipe_fence_handle: one value on a context's monitored fence. The fence holds the context. */
struct amdgpu_wddm_ctx;
struct amdgpu_wddm_fence {
   struct pipe_reference reference;
   struct amdgpu_wddm_ctx *ctx;
   uint64_t value;
   bool submitted; /* false between cs_get_next_fence and the flush that signals it */
};

struct amdgpu_wddm_ctx {
   struct pipe_reference reference;
   struct amdgpu_wddm_winsys *ws;
   D3DKMT_HANDLE context;
   D3DKMT_HANDLE sync;           /* monitored fence, signalled after every submit */
   volatile uint64_t *sync_cpu;  /* its CPU-visible value */
   uint64_t last_value;          /* last value a submit will signal */
   enum pipe_reset_status sw_status;
};

struct amdgpu_wddm_bo {
   struct pb_buffer_lean base;
   struct amdgpu_wddm_winsys *ws;
   uint64_t va;
   D3DKMT_HANDLE handle;
   void *map;
   enum radeon_bo_domain initial_domain;
   enum radeon_bo_flag flags;
   struct radeon_bo_metadata md;
   struct amdgpu_wddm_fence *last_fence; /* last submit that used this BO */
   bool imported;                        /* allocation and VA belong to someone else */
   enum radeon_bo_domain req_domain;     /* the domain asked for (cache key) */
   int64_t cached_at;                    /* os_time_get_nano() when it entered the cache */
   uint32_t cs_id, cs_index;             /* lookup cache: index in the CS with that id */
};

static inline struct amdgpu_wddm_bo *
amdgpu_wddm_bo(struct pb_buffer_lean *buf)
{
   return (struct amdgpu_wddm_bo *)buf;
}

/* Waits until the fence's value is reached; timeout in ns (0: poll, OS_TIMEOUT_INFINITE). */
bool amdgpu_wddm_fence_wait(struct amdgpu_wddm_winsys *ws, struct amdgpu_wddm_fence *f, uint64_t timeout);
void amdgpu_wddm_fence_ref(struct amdgpu_wddm_fence **dst, struct amdgpu_wddm_fence *src);

extern struct amdgpu_wddm_stats amdgpu_wddm_g_stats;
static inline void
amdgpu_wddm_stat_time(uint64_t *total, uint64_t *max, uint64_t us)
{
   __atomic_fetch_add(total, us, __ATOMIC_RELAXED);
   if (us > *max)
      *max = us; /* racy maximum: diagnostics only */
}

struct bc250_alloc_blob;
void amdgpu_wddm_fill_alloc_blob(struct bc250_alloc_blob *blob, uint64_t size, uint64_t alignment,
                                 enum radeon_bo_domain domain, enum radeon_bo_flag flags);
uint32_t amdgpu_wddm_bo_handle(struct pb_buffer_lean *buf);
void amdgpu_wddm_cs_flush_for_map(struct radeon_cmdbuf *rcs);
void amdgpu_wddm_bo_cache_flush(struct amdgpu_wddm_winsys *ws);
void amdgpu_wddm_bo_init_functions(struct amdgpu_wddm_winsys *ws);
void amdgpu_wddm_cs_init_functions(struct amdgpu_wddm_winsys *ws);
void amdgpu_wddm_surface_init_functions(struct amdgpu_wddm_winsys *ws);

#endif
