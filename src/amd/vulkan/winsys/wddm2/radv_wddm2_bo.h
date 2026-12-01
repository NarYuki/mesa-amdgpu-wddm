/*
 * Copyright © 2020 Valve Corporation
 *
 * based on amdgpu winsys.
 * Copyright © 2016 Red Hat.
 * Copyright © 2016 Bas Nieuwenhuizen
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 */

#ifndef RADV_WDDM2_BO_H
#define RADV_WDDM2_BO_H

#include "radv_wddm2_winsys.h"
#include "radv_wddm2_caps.h"

/* GPU VA layout. The 32-bit heap and the start of the general heap are common to every chip:
 * 4..8 GiB is the 32-bit heap (address32_hi = 1), the general heap starts at 8 GiB. The top end
 * depends on the GPUVM width and lives in radv_wddm2_winsys::va (radv_wddm2_va_layout_init):
 *
 *   GFX9+ (48-bit VM, BC-250):
 *     general [8 GiB, 32 TiB), replay [32 TiB, 32 TiB + 4 GiB), PRT alias bit 46.
 *     Both sparse views must stay below the GFX10 canonical-address hole (bit 47).
 *     Ordinary, imported and capture/replay allocations all keep control bit 46 clear.
 *     Linux reference: amdgpu_kms.c AMDGPU_INFO_DEV_INFO VA limits; E33 high-VA controls.
 *   GFX6-8 (40-bit VM, Liverpool/CIK: VM_CONTEXTn_PAGE_TABLE_END_ADDR covers 1 TiB, or less
 *     when the KMD reports a smaller device.virtual_address_max):
 *     general [8 GiB, top - 4 GiB), replay [top - 4 GiB, top), no PRT alias: sparse is off
 *     on GFX7-8 in Mesa (ac_gpu_info.c, "GPU hangs in the VK CTS"), so the null-PRT SMEM
 *     workaround is not needed and address_prt_wa_control_bit stays 0.
 */
#define RADV_WDDM2_HEAP_START          0x0000000200000000ull
#define RADV_WDDM2_32BIT_HEAP_START    0x0000000100000000ull
#define RADV_WDDM2_REPLAY_HEAP_SIZE    (4ull << 32)
#define RADV_WDDM2_GFX9_PRT_CONTROL_BIT RADV_WDDM2_CAPS_GFX9_PRT_CONTROL_BIT
#define RADV_WDDM2_GFX9_REPLAY_HEAP_START (1ull << 45)
#define RADV_WDDM2_GFX6_VA_BITS        40
_Static_assert(RADV_WDDM2_32BIT_HEAP_START >> 32 == RADV_WDDM2_CAPS_ADDRESS32_HI, "address32_hi");

struct radv_wddm2_bo {
   struct radeon_winsys_bo base;
   struct radv_wddm2_winsys *ws;

   enum radeon_bo_flag flags;

   /* Entire OS reservation; base.va may be an aligned interior address. */
   uint64_t reserved_va;
   uint64_t reserved_size;
   uint64_t sparse_high_va;
   bool emulate_sparse_residency;

   void *map;
   uint32_t handle;
   uint32_t resource_handle; /* nonzero for an opened shared WDDM resource */

   struct radeon_bo_metadata md;
};

static inline struct radv_wddm2_bo *
radv_wddm2_bo(struct radeon_winsys_bo *bo)
{
   return (struct radv_wddm2_bo *)bo;
}

struct radv_wddm2_queue;
void radv_wddm2_sparse_groups_clear(struct radv_wddm2_queue *queue);

void radv_wddm2_bo_init_functions(struct radv_wddm2_winsys *ws);

#endif /* RADV_WDDM2_BO_H */
