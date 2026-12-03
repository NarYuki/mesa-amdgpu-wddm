/*
 * Copyright © 2026 the ps4-uefi authors
 * SPDX-License-Identifier: MIT
 */
#ifndef RADV_WDDM2_CAPS_H
#define RADV_WDDM2_CAPS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct radeon_info;
struct drm_amdgpu_info_device;
struct drm_amdgpu_memory_info;

#define RADV_WDDM2_CAPS_SIZE_V3 1472u

/* 4..8 GiB: the 32-bit heap, see radv_wddm2_bo.h. address32_hi must match it. */
#define RADV_WDDM2_CAPS_ADDRESS32_HI 1u
/* GFX9+ sparse alias bit, see radv_wddm2_bo.h. */
#define RADV_WDDM2_CAPS_GFX9_PRT_CONTROL_BIT 46

/* Fill *info (zero-initialised by the caller) from a caps blob. *node_mask receives
 * submittable_node_mask with bit 0 forced. Returns false if the blob is not ours, is older
 * than version 3, or lacks something the chip needs (GFX6-8: the GB_TILE_MODE table). */
bool radv_wddm2_caps_parse(const uint8_t *blob, size_t blob_size, bool compiler_compat_mode,
                           struct radeon_info *info, struct drm_amdgpu_info_device *dev,
                           struct drm_amdgpu_memory_info *mem, uint32_t *node_mask);

#endif
