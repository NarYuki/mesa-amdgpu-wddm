/*
 * Copyright © 2026 the ps4-uefi authors
 * SPDX-License-Identifier: MIT
 *
 * Buffers. Milestone 1: accessors only; creation/mapping are M2 (RADEONSI.md):
 * D3DKMTCreateAllocation2 with a bc250_alloc_blob, ReserveGpuVirtualAddress at a VA from
 * ws->heap / ws->heap_32bit, MapGpuVirtualAddress + MakeResident on the paging queue,
 * Lock2 for CPU maps -- the sequence radv_wddm2_bo.c uses.
 */
#include <stdio.h>

#include "amdgpu_wddm_winsys.h"
#include "util/u_memory.h"

struct amdgpu_wddm_bo {
   struct pb_buffer_lean base;
   uint64_t va;
   D3DKMT_HANDLE handle;
   void *map;
   enum radeon_bo_domain initial_domain;
   enum radeon_bo_flag flags;
   struct radeon_bo_metadata md;
};

static inline struct amdgpu_wddm_bo *
wbo(struct pb_buffer_lean *buf)
{
   return (struct amdgpu_wddm_bo *)buf;
}

static struct pb_buffer_lean *
bo_create(struct radeon_winsys *rws, uint64_t size, unsigned alignment,
          enum radeon_bo_domain domain, enum radeon_bo_flag flags)
{
   fprintf(stderr, "amdgpu-wddm: buffer_create not implemented (M2)\n");
   return NULL;
}

static void
bo_destroy(struct radeon_winsys *rws, struct pb_buffer_lean *buf)
{
   FREE(buf);
}

static void *
bo_map(struct radeon_winsys *rws, struct pb_buffer_lean *buf, struct radeon_cmdbuf *rcs,
       enum pipe_map_flags usage)
{
   return wbo(buf)->map;
}

static void
bo_unmap(struct radeon_winsys *rws, struct pb_buffer_lean *buf)
{
}

static bool
bo_wait(struct radeon_winsys *rws, struct pb_buffer_lean *buf, uint64_t timeout, unsigned usage)
{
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
   /* M5: open a shared WDDM resource (D3DKMTOpenResource2) for DWM redirection surfaces. */
   return NULL;
}

static struct pb_buffer_lean *
bo_from_ptr(struct radeon_winsys *rws, void *pointer, uint64_t size, enum radeon_bo_flag flags)
{
   return NULL; /* no userptr on WDDM */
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
   return false; /* no sparse on GFX7 */
}

static uint64_t bo_va(struct pb_buffer_lean *buf) { return wbo(buf)->va; }
static unsigned bo_reloc_offset(struct pb_buffer_lean *buf) { return 0; }
static enum radeon_bo_domain bo_domain(struct pb_buffer_lean *buf) { return wbo(buf)->initial_domain; }
static enum radeon_bo_flag bo_flags(struct pb_buffer_lean *buf) { return wbo(buf)->flags; }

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
