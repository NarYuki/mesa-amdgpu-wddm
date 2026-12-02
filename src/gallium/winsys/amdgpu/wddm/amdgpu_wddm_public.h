/*
 * Copyright © 2026 the ps4-uefi authors
 * SPDX-License-Identifier: MIT
 *
 * radeonsi on WDDM: the entry point a D3D UMD (d3d10umd target) uses to create the
 * radeon_winsys + pipe_screen for one adapter.
 */
#ifndef AMDGPU_WDDM_PUBLIC_H
#define AMDGPU_WDDM_PUBLIC_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct pipe_screen;
struct pipe_screen_config;
struct radeon_winsys;

/* What the D3D runtime gave the UMD at OpenAdapter time. */
struct amdgpu_wddm_adapter {
   /* Adapter LUID, or 0: the first adapter whose KMD answers KMTQAITYPE_UMDRIVERPRIVATE with
    * a BC25 caps blob (the PS4 has one GPU). */
   uint64_t luid;
   /* Optional: the runtime's pfnQueryAdapterInfoCb, wrapped. Returns the KMD's UMD-private
    * data (the caps blob) without a D3DKMT adapter handle. 0 on success. */
   void *cookie;
   int32_t (*query_umd_private)(void *cookie, void *data, uint32_t size);
};

/* An allocation that someone else created and mapped (the D3D runtime through pfnAllocateCb and
 * pfnMapGpuVirtualAddressCb, in this process's GPU VA space), imported with resource_from_handle:
 * whandle.type = WINSYS_HANDLE_TYPE_D3D12_RES, whandle.com_obj = &import. The winsys neither frees
 * the allocation nor unmaps the VA. */
struct amdgpu_wddm_import {
   uint32_t allocation; /* D3DKMT_HANDLE */
   uint64_t va;
   uint64_t size;
   void *cpu;           /* CPU mapping if the owner has one (Lock2), else NULL */
};

typedef struct pipe_screen *(*amdgpu_wddm_screen_create_t)(struct radeon_winsys *,
                                                           const struct pipe_screen_config *,
                                                           uint64_t);

struct radeon_winsys *
amdgpu_wddm_winsys_create(const struct amdgpu_wddm_adapter *adapter,
                          const struct pipe_screen_config *config,
                          amdgpu_wddm_screen_create_t screen_create, uint64_t debug_flags);

/* Process-wide winsys counters since the last call (taken and reset), for the UMD trace. */
struct amdgpu_wddm_stats {
   uint64_t submits, submit_us, submit_max_us;
   uint64_t fence_waits, fence_wait_us, fence_wait_max_us;
   uint64_t bo_kernel_creates, bo_cache_hits, map_waits, map_wait_us;
};
void amdgpu_wddm_stats_take(struct amdgpu_wddm_stats *out);

/* radeonsi's WDDM entry point (si_pipe.c). */
struct pipe_screen *
radeonsi_screen_create_wddm(const struct amdgpu_wddm_adapter *adapter,
                            const struct pipe_screen_config *config);

/* A linear 32 bit texture of that screen as another driver of the process can take it: its GPU virtual address
 * (the process's address space) and its pitch in bytes. false for anything else. (si_pipe.c) */
struct pipe_resource;
bool radeonsi_wddm_resource_linear(struct pipe_resource *res, uint64_t *va, unsigned *pitch_bytes);

#ifdef __cplusplus
}
#endif

#endif
