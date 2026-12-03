/*
 * Copyright © 2026 the ps4-uefi authors
 * SPDX-License-Identifier: MIT
 *
 * The caps blob (driver/contract/bc250_umd_private.h, version 3, 1472 bytes) that the KMD
 * returns for KMTQAITYPE_UMDRIVERPRIVATE, turned into radeon_info. Moved out of
 * radv_wddm2_winsys.c unchanged in substance so that it has no Windows dependency and the
 * same code can be compiled into a host test (windows/ps4gpu/umd/test in ps4-uefi).
 */

#include <stdio.h>
#include <string.h>

#include "radv_wddm2_caps.h"
#include "radv_wddm2_bc250.h"
#include "common/ac_gpu_info.h"
#include "common/ac_linux_drm.h"
#include "common/amd_family.h"
#include "util/macros.h"

/* Offsets of driver/contract/bc250_umd_private.h version 3, checked by blob_off.c. */
#define BC250_OFF_DEVICE 16u
#define BC250_OFF_MEMORY 464u
#define BC250_OFF_HW_IP 560u
#define BC250_OFF_HW_IP_MASK 960u
#define BC250_OFF_HW_IP_INST 964u
#define BC250_OFF_GB_ADDR 1008u
#define BC250_OFF_MC_ARB 1012u
#define BC250_OFF_TILE_MODE 1016u       /* tiling.gb_tile_mode[32], GFX6-8 only */
#define BC250_OFF_MACRO_TILE_MODE 1144u /* tiling.gb_macro_tile_mode[16], GFX7-8 only */
#define BC250_OFF_FW_ME 1208u
#define BC250_OFF_FW_PFP 1216u
#define BC250_OFF_FW_MEC 1232u
#define BC250_OFF_DRM_MAJOR 1272u
#define BC250_OFF_ADDR32 1284u
#define BC250_OFF_MAX_IBS 1344u
#define BC250_OFF_NODE_MASK 1408u       /* version 3: submittable_node_mask */

static uint32_t
bc250_rd32(const uint8_t *p, uint32_t off)
{
   uint32_t v;
   memcpy(&v, p + off, sizeof(v));
   return v;
}

static uint64_t
bc250_rd64(const uint8_t *p, uint32_t off)
{
   uint64_t v;
   memcpy(&v, p + off, sizeof(v));
   return v;
}

bool
radv_wddm2_caps_parse(const uint8_t *blob, size_t blob_size, bool compiler_compat_mode,
                      struct radeon_info *info, struct drm_amdgpu_info_device *dev,
                      struct drm_amdgpu_memory_info *mem, uint32_t *node_mask)
{
   struct amdgpu_gpu_info amdinfo = {0};
   uint32_t mask, i;

   _Static_assert(sizeof(*dev) == 448, "BC-250 device blob is the kernel's 448-byte structure");
   /* ac_linux_drm.h's hw-ip struct drops the kernel's capabilities_flags, so it is not the
    * 40-byte record. The fields below are copied from those kernel offsets.
    */

   if (blob_size < RADV_WDDM2_CAPS_SIZE_V3 || bc250_rd32(blob, 0) != BC250_CAPS_MAGIC ||
       bc250_rd32(blob, 4) < 3 || bc250_rd32(blob, 8) < RADV_WDDM2_CAPS_SIZE_V3)
      return false;

   memcpy(dev, blob + BC250_OFF_DEVICE, sizeof(*dev));
   mem->vram.total_heap_size = bc250_rd64(blob, BC250_OFF_MEMORY + 0 * 32);
   mem->cpu_accessible_vram.total_heap_size = bc250_rd64(blob, BC250_OFF_MEMORY + 1 * 32);
   mem->gtt.total_heap_size = bc250_rd64(blob, BC250_OFF_MEMORY + 2 * 32);

   info->drm_major = bc250_rd32(blob, BC250_OFF_DRM_MAJOR);
   info->drm_minor = bc250_rd32(blob, BC250_OFF_DRM_MAJOR + 4);
   info->drm_patchlevel = bc250_rd32(blob, BC250_OFF_DRM_MAJOR + 8);
   info->is_amdgpu = true;
   /* This is a winsys VA policy, not a hardware capability. The reference
    * blob carries Linux's high VA aperture; WDDM allocates 32-bit BOs in
    * RADV_WDDM2_32BIT_HEAP_START. Shader pointer expansion must match it.
    * 4 GiB is inside the 40-bit GFX6-8 VM too, so this holds on every chip. */
   info->address32_hi = RADV_WDDM2_CAPS_ADDRESS32_HI;
   info->userq_ip_mask = 0;

   /* Bit 2 of submittable_node_mask: node 2, the compute node, is open. ac_fill_hw_ip_info keeps the
    * COMPUTE IP only then (upstream amdgpu-wddm). */
   info->has_bc250_compute_node = (bc250_rd32(blob, BC250_OFF_NODE_MASK) & (1u << BC250_NODE_COMPUTE)) != 0;
   mask = bc250_rd32(blob, BC250_OFF_HW_IP_MASK);
   for (i = 0; i < 10 && i < AMD_NUM_IP_TYPES; i++) {
      struct drm_amdgpu_info_hw_ip ip;
      uint32_t base;
      if (!(mask & (1u << i)))
         continue;
      base = BC250_OFF_HW_IP + i * 40u;
      memset(&ip, 0, sizeof(ip));
      ip.hw_ip_version_major = bc250_rd32(blob, base + 0);
      ip.hw_ip_version_minor = bc250_rd32(blob, base + 4);
      /* kernel +8 is capabilities_flags (u64); Mesa's struct has no such field */
      ip.ib_start_alignment = bc250_rd32(blob, base + 16);
      ip.ib_size_alignment = bc250_rd32(blob, base + 20);
      ip.available_rings = bc250_rd32(blob, base + 24);
      ip.ip_discovery_version = bc250_rd32(blob, base + 28);
      if (ac_fill_hw_ip_info(info, dev, i, &ip))
         info->ip[i].num_instances = bc250_rd32(blob, BC250_OFF_HW_IP_INST + i * 4);
   }

   info->me_fw_version = bc250_rd32(blob, BC250_OFF_FW_ME);
   info->me_fw_feature = bc250_rd32(blob, BC250_OFF_FW_ME + 4);
   info->pfp_fw_version = bc250_rd32(blob, BC250_OFF_FW_PFP);
   info->pfp_fw_feature = bc250_rd32(blob, BC250_OFF_FW_PFP + 4);
   info->mec_fw_version = bc250_rd32(blob, BC250_OFF_FW_MEC);
   info->mec_fw_feature = bc250_rd32(blob, BC250_OFF_FW_MEC + 4);

   if (!ac_identify_chip(info, dev)) {
      fprintf(stderr, "radv-wddm2: ac_identify_chip refused the caps blob\n");
      return false;
   }

   /* Contract: 0 means "not measured", fall back exactly as Mesa does without the query. */
   ac_get_default_max_submitted_ibs(info);
   for (i = 0; i < 10 && i < AMD_NUM_IP_TYPES; i++) {
      uint32_t n = bc250_rd32(blob, BC250_OFF_MAX_IBS + i * 4);
      if (n)
         info->max_submitted_ibs[i] = n;
   }

   ac_fill_memory_info(info, dev, mem);
   ac_fill_hw_info(info, dev);
   amdinfo.gb_addr_cfg = bc250_rd32(blob, BC250_OFF_GB_ADDR);
   amdinfo.mc_arb_ramcfg = bc250_rd32(blob, BC250_OFF_MC_ARB);
   for (i = 0; i < 32; i++)
      amdinfo.gb_tile_mode[i] = bc250_rd32(blob, BC250_OFF_TILE_MODE + i * 4);
   for (i = 0; i < 16; i++)
      amdinfo.gb_macro_tile_mode[i] = bc250_rd32(blob, BC250_OFF_MACRO_TILE_MODE + i * 4);
   /* GFX6-8 derive num_tile_pipes and every legacy surface layout from these tables
    * (ac_fill_tiling_info, addrlib CiLib). An all-zero table would silently mean P2/linear. */
   if (info->gfx_level < GFX9 && !amdinfo.gb_tile_mode[14]) {
      fprintf(stderr, "radv-wddm2: caps blob has no GB_TILE_MODE table, required before GFX9\n");
      return false;
   }
   ac_fill_tiling_info(info, &amdinfo);
   ac_fill_feature_info(info, dev);
   ac_fill_bug_info(info);
   ac_fill_tess_info(info);
   ac_fill_compiler_info(info, dev, compiler_compat_mode);
   ac_fill_raster_config(info);
   ac_fill_scratch_info(info);

   /* Native paired-view controls pass (E33). Sparse remains experimental
    * until shader/image and queued PTE relocation coverage is complete. */
   /* GFX9+ only: GFX6-8 have a 40-bit VM and no sparse in Mesa, so no alias view. */
   info->address_prt_wa_control_bit = info->gfx_level >= GFX9 ? RADV_WDDM2_CAPS_GFX9_PRT_CONTROL_BIT : 0;
   info->has_sparse = false;
   info->has_vm_always_valid = true;
   info->has_timeline_syncobj = true;
   info->spi_cu_en = ~0u;
   /* PS4 (Liverpool): PS4_CU_EN=<hex> is the compute unit mask of COMPUTE_STATIC_THREAD_MGMT and the SPI CU
    * enables, to try the mask the kernel driver reads from the fuses (0x3EF: ten CUs a shader engine, CU 4
    * inactive) against the all-ones default. */
   if (info->family == CHIP_LIVERPOOL && getenv("PS4_CU_EN"))
      info->spi_cu_en = (uint32_t)strtoul(getenv("PS4_CU_EN"), NULL, 16);
   info->pcie_gen = dev->pcie_gen;
   info->pcie_num_lanes = dev->pcie_num_lanes;
   info->max_gflops = (info->gfx_level >= GFX11 ? 256 : 128) * info->num_cu * info->max_gpu_freq_mhz / 1000;
   /* As ac_query_gpu_info (upstream amdgpu-wddm): shader allocations need the instruction prefetch padding. */
   info->instr_prefetch_distance = !info->has_graphics && info->family >= CHIP_MI200 ? 16 :
                                   info->gfx_level >= GFX10 ? 3 : 0;

   /* Queues a UMD may open (contract v3, ADR 0013): node 0 GFX always, node 2 one MEC compute
    * queue when bit 2 is set, node 1 (SDMA) never. Whatever hw_ip[] says, a queue family RADV
    * exposes must have a node behind it, so clamp the IP table to the node mask. */
   *node_mask = bc250_rd32(blob, BC250_OFF_NODE_MASK) | (1u << BC250_NODE_GFX);
   if (!(*node_mask & (1u << BC250_NODE_COMPUTE)))
      info->ip[AMD_IP_COMPUTE].num_queues = 0;
   else
      info->ip[AMD_IP_COMPUTE].num_queues = MIN2(info->ip[AMD_IP_COMPUTE].num_queues, 1);
   info->ip[AMD_IP_SDMA].num_queues = 0;

   return true;
}

