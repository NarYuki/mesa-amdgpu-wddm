/*
 * Copyright © 2026 the ps4-uefi authors
 * SPDX-License-Identifier: MIT
 */
#ifndef AMDGPU_WDDM_WINSYS_H
#define AMDGPU_WDDM_WINSYS_H

#include "winsys/radeon_winsys.h"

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
   bool vram_cpu_refused; /* KMD refused CPU-visible VRAM once: mappable BOs go to GTT */
};

static inline struct amdgpu_wddm_winsys *
amdgpu_wddm_winsys(struct radeon_winsys *ws)
{
   return (struct amdgpu_wddm_winsys *)ws;
}

struct bc250_alloc_blob;
void amdgpu_wddm_fill_alloc_blob(struct bc250_alloc_blob *blob, uint64_t size, uint64_t alignment,
                                 enum radeon_bo_domain domain, enum radeon_bo_flag flags);
uint32_t amdgpu_wddm_bo_handle(struct pb_buffer_lean *buf);
void amdgpu_wddm_bo_init_functions(struct amdgpu_wddm_winsys *ws);
void amdgpu_wddm_cs_init_functions(struct amdgpu_wddm_winsys *ws);
void amdgpu_wddm_surface_init_functions(struct amdgpu_wddm_winsys *ws);

#endif
