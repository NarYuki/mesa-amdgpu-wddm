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

typedef struct pipe_screen *(*amdgpu_wddm_screen_create_t)(struct radeon_winsys *,
                                                           const struct pipe_screen_config *,
                                                           uint64_t);

struct radeon_winsys *
amdgpu_wddm_winsys_create(const struct amdgpu_wddm_adapter *adapter,
                          const struct pipe_screen_config *config,
                          amdgpu_wddm_screen_create_t screen_create, uint64_t debug_flags);

/* radeonsi's WDDM entry point (si_pipe.c). */
struct pipe_screen *
radeonsi_screen_create_wddm(const struct amdgpu_wddm_adapter *adapter,
                            const struct pipe_screen_config *config);

#ifdef __cplusplus
}
#endif

#endif
