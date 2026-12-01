/*
 * Copyright © 2026 the ps4-uefi authors
 * SPDX-License-Identifier: MIT
 *
 * Contexts, command streams and fences. Milestone 1: stubs that fail cleanly. M3
 * (RADEONSI.md): D3DKMTCreateContextVirtual with a bc250_context_blob on the 3D node,
 * IBs in a GTT BO, D3DKMTSubmitCommand with a bc250_submit_blob, a monitored fence per
 * context as the pipe_fence_handle -- the radv_wddm2_cs.c bc250 path.
 */
#include <stdio.h>

#include "amdgpu_wddm_winsys.h"

static struct radeon_winsys_ctx *
ctx_create(struct radeon_winsys *rws, unsigned flags)
{
   fprintf(stderr, "amdgpu-wddm: ctx_create not implemented (M3)\n");
   return NULL;
}

static void ctx_destroy(struct radeon_winsys_ctx *ctx) {}

static void
ctx_set_sw_reset_status(struct radeon_winsys_ctx *ctx, enum pipe_reset_status status,
                        const char *format, ...)
{
}

static enum pipe_reset_status
ctx_query_reset_status(struct radeon_winsys_ctx *ctx, bool full_reset_only, bool *needs_reset,
                       bool *reset_completed)
{
   if (needs_reset)
      *needs_reset = false;
   if (reset_completed)
      *reset_completed = false;
   return PIPE_NO_RESET;
}

static bool
cs_create(struct radeon_cmdbuf *rcs, struct radeon_winsys_ctx *ctx, enum amd_ip_type ip_type,
          void (*flush)(void *ctx, unsigned flags, struct pipe_fence_handle **fence),
          void *flush_ctx)
{
   return false;
}

static void cs_destroy(struct radeon_cmdbuf *rcs) {}

static unsigned
cs_add_buffer(struct radeon_cmdbuf *rcs, struct pb_buffer_lean *buf, unsigned usage,
              enum radeon_bo_domain domain)
{
   return 0;
}

static int cs_lookup_buffer(struct radeon_cmdbuf *rcs, struct pb_buffer_lean *buf) { return -1; }
static bool cs_validate(struct radeon_cmdbuf *rcs) { return true; }
static bool cs_check_space(struct radeon_cmdbuf *rcs, unsigned dw) { return false; }

static unsigned
cs_get_buffer_list(struct radeon_cmdbuf *rcs, struct radeon_bo_list_item *list)
{
   return 0;
}

static int
cs_flush(struct radeon_cmdbuf *rcs, unsigned flags, struct pipe_fence_handle **fence)
{
   if (fence)
      *fence = NULL;
   return -1;
}

static struct pipe_fence_handle *cs_get_next_fence(struct radeon_cmdbuf *rcs) { return NULL; }

static bool
cs_is_buffer_referenced(struct radeon_cmdbuf *rcs, struct pb_buffer_lean *buf, unsigned usage)
{
   return false;
}

static bool
cs_request_feature(struct radeon_cmdbuf *rcs, enum radeon_feature_id fid, bool enable)
{
   return false;
}

static void cs_sync_flush(struct radeon_cmdbuf *rcs) {}

static void
cs_add_fence_dependency(struct radeon_cmdbuf *rcs, struct pipe_fence_handle *fence, uint64_t point)
{
}

static void
cs_add_syncobj_signal(struct radeon_cmdbuf *rcs, struct pipe_fence_handle *fence, uint64_t point)
{
}

static enum amd_ip_type cs_get_ip_type(struct radeon_cmdbuf *rcs) { return AMD_IP_GFX; }

static bool
fence_wait(struct radeon_winsys *rws, struct pipe_fence_handle *fence, uint64_t timeout)
{
   return true;
}

static void
fence_reference(struct radeon_winsys *rws, struct pipe_fence_handle **dst,
                struct pipe_fence_handle *src)
{
   *dst = src;
}

static struct pipe_fence_handle *semaphore_create(struct radeon_winsys *rws) { return NULL; }
static struct pipe_fence_handle *fence_import(struct radeon_winsys *rws, int fd) { return NULL; }
static int fence_export(struct radeon_winsys *rws, struct pipe_fence_handle *f) { return -1; }
static int export_signalled(struct radeon_winsys *rws) { return -1; }
static bool cs_is_secure(struct radeon_cmdbuf *rcs) { return false; }
static bool cs_set_pstate(struct radeon_cmdbuf *rcs, enum radeon_ctx_pstate state) { return false; }

void
amdgpu_wddm_cs_init_functions(struct amdgpu_wddm_winsys *ws)
{
   ws->base.ctx_create = ctx_create;
   ws->base.ctx_destroy = ctx_destroy;
   ws->base.ctx_set_sw_reset_status = ctx_set_sw_reset_status;
   ws->base.ctx_query_reset_status = ctx_query_reset_status;
   ws->base.cs_create = cs_create;
   ws->base.cs_destroy = cs_destroy;
   ws->base.cs_add_buffer = cs_add_buffer;
   ws->base.cs_lookup_buffer = cs_lookup_buffer;
   ws->base.cs_validate = cs_validate;
   ws->base.cs_check_space = cs_check_space;
   ws->base.cs_get_buffer_list = cs_get_buffer_list;
   ws->base.cs_flush = cs_flush;
   ws->base.cs_get_next_fence = cs_get_next_fence;
   ws->base.cs_is_buffer_referenced = cs_is_buffer_referenced;
   ws->base.cs_request_feature = cs_request_feature;
   ws->base.cs_sync_flush = cs_sync_flush;
   ws->base.cs_add_fence_dependency = cs_add_fence_dependency;
   ws->base.cs_add_syncobj_signal = cs_add_syncobj_signal;
   ws->base.cs_get_ip_type = cs_get_ip_type;
   ws->base.fence_wait = fence_wait;
   ws->base.fence_reference = fence_reference;
   ws->base.semaphore_create = semaphore_create;
   ws->base.fence_import_syncobj = fence_import;
   ws->base.fence_import_sync_file = fence_import;
   ws->base.fence_export_sync_file = fence_export;
   ws->base.export_signalled_sync_file = export_signalled;
   ws->base.cs_is_secure = cs_is_secure;
   ws->base.cs_set_pstate = cs_set_pstate;
}
