/*
 * Copyright © 2026 the ps4-uefi authors
 * SPDX-License-Identifier: MIT
 *
 * Contexts, command streams and fences on the bc250kmd contract, the submission model of the
 * bc250 path of radv_wddm2_cs.c:
 *   context  CreateContextVirtual on node 0 with a BC2C v2 blob (IP GFX), plus a monitored fence;
 *   submit   the CS is built in CPU memory, copied into a GTT IB BO, SubmitCommand with a BC2S
 *            blob (one IB), then SignalSynchronizationObjectFromGpu2(fence, value + 1);
 *   fence    {context, value}; done when the fence's CPU-visible value reaches it.
 * Only GFX is a queue (no compute/SDMA rings for radeonsi yet). No chaining: one IB per flush,
 * at most the GFX7 IB_SIZE field (2^20 dwords).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <immintrin.h>

#include "amdgpu_wddm_winsys.h"
#include "sid.h"
#include "util/os_time.h"
#include "util/u_math.h"
#include "util/u_memory.h"
#include "winsys/wddm2/radv_wddm2_bc250.h"

#define CS_INITIAL_DW   (16 * 1024)
#define CS_MAX_DW       (1u << 20) /* GFX7 INDIRECT_BUFFER IB_SIZE */
#define CS_EPILOG_DW    16         /* room for padding */
#define IB_SLOTS        4

struct amdgpu_wddm_stats amdgpu_wddm_g_stats;

void
amdgpu_wddm_stats_take(struct amdgpu_wddm_stats *out)
{
   *out = amdgpu_wddm_g_stats;
   memset(&amdgpu_wddm_g_stats, 0, sizeof(amdgpu_wddm_g_stats));
}

/* ---- fences ---- */

static void
ctx_ref(struct amdgpu_wddm_ctx **dst, struct amdgpu_wddm_ctx *src);

void
amdgpu_wddm_fence_ref(struct amdgpu_wddm_fence **dst, struct amdgpu_wddm_fence *src)
{
   struct amdgpu_wddm_fence *old = *dst;
   if (pipe_reference(old ? &old->reference : NULL, src ? &src->reference : NULL)) {
      ctx_ref(&old->ctx, NULL);
      FREE(old);
   }
   *dst = src;
}

static struct amdgpu_wddm_fence *
fence_create(struct amdgpu_wddm_ctx *ctx)
{
   struct amdgpu_wddm_fence *f = CALLOC_STRUCT(amdgpu_wddm_fence);
   if (!f)
      return NULL;
   pipe_reference_init(&f->reference, 1);
   ctx_ref(&f->ctx, ctx);
   return f;
}

static bool
fence_signalled(struct amdgpu_wddm_fence *f)
{
   return f->submitted && *f->ctx->sync_cpu >= f->value;
}

static bool fence_wait_blocking(struct amdgpu_wddm_winsys *ws, struct amdgpu_wddm_fence *f, uint64_t timeout);

bool
amdgpu_wddm_fence_wait(struct amdgpu_wddm_winsys *ws, struct amdgpu_wddm_fence *f, uint64_t timeout)
{
   if (!f)
      return true;
   if (fence_signalled(f))
      return true;
   if (!timeout)
      return false;
   if (!f->submitted)
      return false; /* deferred fence whose flush never happened: not waitable */
   const int64_t t0 = os_time_get_nano();
   bool r = fence_wait_blocking(ws, f, timeout);
   __atomic_fetch_add(&amdgpu_wddm_g_stats.fence_waits, 1, __ATOMIC_RELAXED);
   amdgpu_wddm_stat_time(&amdgpu_wddm_g_stats.fence_wait_us, &amdgpu_wddm_g_stats.fence_wait_max_us,
                         (uint64_t)(os_time_get_nano() - t0) / 1000);
   return r;
}

static bool
fence_wait_blocking(struct amdgpu_wddm_winsys *ws, struct amdgpu_wddm_fence *f, uint64_t timeout)
{

   if (timeout == OS_TIMEOUT_INFINITE) {
      D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMCPU w = {
         .hDevice = ws->device,
         .ObjectCount = 1,
         .ObjectHandleArray = &f->ctx->sync,
         .FenceValueArray = &f->value,
      };
      return NT_SUCCESS(ws->kmt.WaitForSynchronizationObjectFromCpu(&w)) || fence_signalled(f);
   }

#ifndef AMDGPU_WDDM_HOST_TEST
   /* Bounded wait without polling: dxgkrnl signals an event when the value is reached, and the
    * wait on it is bounded. (Sleep-based polling slept a whole timer tick, ~15 ms, per wait: the
    * 8-15 ms fence latency and the bursty frame rate seen on the PS4.) */
   {
      HANDLE ev = CreateEventA(NULL, TRUE, FALSE, NULL);
      if (ev) {
         D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMCPU w = {
            .hDevice = ws->device,
            .ObjectCount = 1,
            .ObjectHandleArray = &f->ctx->sync,
            .FenceValueArray = &f->value,
            .hAsyncEvent = ev,
         };
         bool ok = false;
         if (NT_SUCCESS(ws->kmt.WaitForSynchronizationObjectFromCpu(&w))) {
            uint64_t ms = timeout / 1000000 + 1;
            ok = WaitForSingleObject(ev, ms >= INFINITE ? INFINITE - 1 : (DWORD)ms) == WAIT_OBJECT_0;
         }
         CloseHandle(ev);
         return ok || fence_signalled(f);
      }
   }
#endif
   /* Bounded wait: poll the CPU-visible fence value, so a GPU hang ends in false, not a freeze. */
   int64_t end = os_time_get_nano() + (int64_t)MIN2(timeout, (uint64_t)INT64_MAX / 2);
   while (!fence_signalled(f)) {
      if (os_time_get_nano() >= end)
         return false;
      os_time_sleep(50);
   }
   return true;
}

static bool
ws_fence_wait(struct radeon_winsys *rws, struct pipe_fence_handle *fence, uint64_t timeout)
{
   return amdgpu_wddm_fence_wait(amdgpu_wddm_winsys(rws), (struct amdgpu_wddm_fence *)fence, timeout);
}

static void
ws_fence_reference(struct radeon_winsys *rws, struct pipe_fence_handle **dst,
                   struct pipe_fence_handle *src)
{
   amdgpu_wddm_fence_ref((struct amdgpu_wddm_fence **)dst, (struct amdgpu_wddm_fence *)src);
}

/* ---- contexts ---- */

static void
ctx_free(struct amdgpu_wddm_ctx *ctx)
{
   struct amdgpu_wddm_winsys *ws = ctx->ws;
   if (ctx->context) {
      D3DKMT_DESTROYCONTEXT d = {.hContext = ctx->context};
      ws->kmt.DestroyContext(&d);
   }
   if (ctx->sync) {
      D3DKMT_DESTROYSYNCHRONIZATIONOBJECT d = {.hSyncObject = ctx->sync};
      ws->kmt.DestroySynchronizationObject(&d);
   }
   FREE(ctx);
}

static void
ctx_ref(struct amdgpu_wddm_ctx **dst, struct amdgpu_wddm_ctx *src)
{
   struct amdgpu_wddm_ctx *old = *dst;
   if (pipe_reference(old ? &old->reference : NULL, src ? &src->reference : NULL))
      ctx_free(old);
   *dst = src;
}

static struct radeon_winsys_ctx *
ctx_create(struct radeon_winsys *rws, unsigned flags)
{
   struct amdgpu_wddm_winsys *ws = amdgpu_wddm_winsys(rws);
   struct amdgpu_wddm_ctx *ctx = CALLOC_STRUCT(amdgpu_wddm_ctx);
   NTSTATUS st;

   if (!ctx)
      return NULL;
   pipe_reference_init(&ctx->reference, 1);
   ctx->ws = ws;

   struct bc250_context_blob blob;
   memset(&blob, 0, sizeof(blob));
   blob.magic = BC250_CONTEXT_MAGIC;
   blob.version = 2;
   blob.size = sizeof(blob);
   blob.ip_type = BC250_IP_GFX;
   blob.node_ordinal = BC250_NODE_GFX;
   D3DKMT_CREATECONTEXTVIRTUAL cc = {
      .hDevice = ws->device,
      .NodeOrdinal = BC250_NODE_GFX,
      .EngineAffinity = 1,
      .pPrivateDriverData = &blob,
      .PrivateDriverDataSize = sizeof(blob),
      .ClientHint = D3DKMT_CLIENTHINT_DX11,
   };
   st = ws->kmt.CreateContextVirtual(&cc);
   if (!NT_SUCCESS(st)) {
      fprintf(stderr, "amdgpu-wddm: CreateContextVirtual failed 0x%x\n", (unsigned)st);
      goto fail;
   }
   ctx->context = cc.hContext;

   D3DKMT_CREATESYNCHRONIZATIONOBJECT2 cs = {.hDevice = ws->device};
   cs.Info.Type = D3DDDI_MONITORED_FENCE;
   cs.Info.MonitoredFence.InitialFenceValue = 0;
   cs.Info.MonitoredFence.EngineAffinity = 1;
   st = ws->kmt.CreateSynchronizationObject2(&cs);
   if (!NT_SUCCESS(st)) {
      fprintf(stderr, "amdgpu-wddm: monitored fence failed 0x%x\n", (unsigned)st);
      goto fail;
   }
   ctx->sync = cs.hSyncObject;
   ctx->sync_cpu = (volatile uint64_t *)cs.Info.MonitoredFence.FenceValueCPUVirtualAddress;
   return (struct radeon_winsys_ctx *)ctx;

fail:
   ctx_free(ctx);
   return NULL;
}

static void
ctx_destroy(struct radeon_winsys_ctx *rctx)
{
   struct amdgpu_wddm_ctx *ctx = (struct amdgpu_wddm_ctx *)rctx;
   ctx_ref(&ctx, NULL);
}

static void
ctx_set_sw_reset_status(struct radeon_winsys_ctx *rctx, enum pipe_reset_status status,
                        const char *format, ...)
{
   struct amdgpu_wddm_ctx *ctx = (struct amdgpu_wddm_ctx *)rctx;
   if (ctx->sw_status == PIPE_NO_RESET)
      ctx->sw_status = status;
}

static enum pipe_reset_status
ctx_query_reset_status(struct radeon_winsys_ctx *rctx, bool full_reset_only, bool *needs_reset,
                       bool *reset_completed)
{
   struct amdgpu_wddm_ctx *ctx = (struct amdgpu_wddm_ctx *)rctx;
   /* TODO(M6): D3DKMTGetDeviceState / TDR. */
   if (needs_reset)
      *needs_reset = ctx->sw_status != PIPE_NO_RESET;
   if (reset_completed)
      *reset_completed = false;
   return ctx->sw_status;
}

/* ---- command streams ---- */

struct ib_slot {
   struct pb_buffer_lean *bo;
   uint32_t *map;
   struct amdgpu_wddm_fence *fence;
};

#define CS_BO_HASH_BITS 14
#define CS_BO_HASH_SIZE (1u << CS_BO_HASH_BITS)

struct amdgpu_wddm_cs {
   struct amdgpu_wddm_winsys *ws;
   struct amdgpu_wddm_ctx *ctx;
   enum amd_ip_type ip_type;
   uint32_t id;
   void (*flush)(void *ctx, unsigned flags, struct pipe_fence_handle **fence);
   void *flush_ctx;

   struct amdgpu_wddm_bo **bos;
   unsigned num_bos, max_bos;
   /* Where a buffer is in bos, by a hash of its address (-1: no buffer with this hash is in the list), as the
    * hash list of the Linux winsys. Without it a buffer that is not in the list yet was looked for by walking
    * the whole list: a frame of 8000 draws from 8000 vertex buffers spent 57 % of the driver's time there. */
   int32_t bo_hash[CS_BO_HASH_SIZE];

   struct amdgpu_wddm_fence *next_fence; /* handed out by cs_get_next_fence */
   struct ib_slot slots[IB_SLOTS];
   unsigned next_slot;
};

static inline struct amdgpu_wddm_cs *
wcs(struct radeon_cmdbuf *rcs)
{
   return (struct amdgpu_wddm_cs *)rcs->priv;
}

static uint32_t cs_next_id = 1;

static bool
cs_create(struct radeon_cmdbuf *rcs, struct radeon_winsys_ctx *rctx, enum amd_ip_type ip_type,
          void (*flush)(void *ctx, unsigned flags, struct pipe_fence_handle **fence),
          void *flush_ctx)
{
   struct amdgpu_wddm_ctx *ctx = (struct amdgpu_wddm_ctx *)rctx;

   if (ip_type != AMD_IP_GFX)
      return false; /* only the GFX node is a queue on this contract (for now) */

   struct amdgpu_wddm_cs *cs = CALLOC_STRUCT(amdgpu_wddm_cs);
   if (!cs)
      return false;
   cs->ws = ctx->ws;
   ctx_ref(&cs->ctx, ctx);
   cs->ip_type = ip_type;
   cs->id = __atomic_fetch_add(&cs_next_id, 1, __ATOMIC_RELAXED);
   memset(cs->bo_hash, 0xff, sizeof(cs->bo_hash));
   cs->flush = flush;
   cs->flush_ctx = flush_ctx;

   memset(rcs, 0, sizeof(*rcs));
   rcs->current.buf = MALLOC(CS_INITIAL_DW * 4);
   if (!rcs->current.buf) {
      ctx_ref(&cs->ctx, NULL);
      FREE(cs);
      return false;
   }
   rcs->current.max_dw = CS_INITIAL_DW - CS_EPILOG_DW;
   rcs->priv = cs;
   return true;
}

static inline unsigned
cs_bo_hash(const struct amdgpu_wddm_bo *bo)
{
   return (unsigned)(((uintptr_t)bo >> 6) * 2654435761u) >> (32 - CS_BO_HASH_BITS);
}

static void
cs_clear_buffers(struct amdgpu_wddm_cs *cs)
{
   if (cs->num_bos)
      memset(cs->bo_hash, 0xff, sizeof(cs->bo_hash));
   for (unsigned i = 0; i < cs->num_bos; i++) {
      struct pb_buffer_lean *b = &cs->bos[i]->base;
      cs->bos[i]->cs_id = 0;
      radeon_bo_reference(&cs->ws->base, &b, NULL);
   }
   cs->num_bos = 0;
}

static void
cs_destroy(struct radeon_cmdbuf *rcs)
{
   struct amdgpu_wddm_cs *cs = wcs(rcs);
   if (!cs)
      return;
   cs_clear_buffers(cs);
   FREE(cs->bos);
   for (unsigned i = 0; i < IB_SLOTS; i++) {
      /* IB BOs wait for their own last fence in buffer_destroy. */
      amdgpu_wddm_fence_ref(&cs->slots[i].fence, NULL);
      if (cs->slots[i].bo)
         radeon_bo_reference(&cs->ws->base, &cs->slots[i].bo, NULL);
   }
   amdgpu_wddm_fence_ref(&cs->next_fence, NULL);
   ctx_ref(&cs->ctx, NULL);
   FREE(rcs->current.buf);
   FREE(cs);
   rcs->priv = NULL;
   rcs->current.buf = NULL;
}

static int
cs_lookup_buffer(struct radeon_cmdbuf *rcs, struct pb_buffer_lean *buf)
{
   struct amdgpu_wddm_cs *cs = wcs(rcs);
   struct amdgpu_wddm_bo *bo = amdgpu_wddm_bo(buf);
   if (bo->cs_id == cs->id && bo->cs_index < cs->num_bos && cs->bos[bo->cs_index] == bo)
      return bo->cs_index;
   const int32_t hint = cs->bo_hash[cs_bo_hash(bo)];
   if (hint < 0)
      return -1;                       /* nothing with this hash was added: not in the list */
   if ((unsigned)hint < cs->num_bos && cs->bos[hint] == bo)
      return hint;
   /* Another buffer with the same hash was added last: the list itself decides. */
   for (unsigned i = 0; i < cs->num_bos; i++)
      if (cs->bos[i] == bo) {
         cs->bo_hash[cs_bo_hash(bo)] = (int32_t)i;
         return i;
      }
   return -1;
}

static unsigned
cs_add_buffer(struct radeon_cmdbuf *rcs, struct pb_buffer_lean *buf, unsigned usage,
              enum radeon_bo_domain domain)
{
   struct amdgpu_wddm_cs *cs = wcs(rcs);
   struct amdgpu_wddm_bo *bo = amdgpu_wddm_bo(buf);
   int i = cs_lookup_buffer(rcs, buf);
   if (i >= 0)
      return i;
   if (cs->num_bos == cs->max_bos) {
      unsigned n = MAX2(64, cs->max_bos * 2);
      void *p = REALLOC(cs->bos, cs->max_bos * sizeof(*cs->bos), n * sizeof(*cs->bos));
      if (!p)
         return 0;
      cs->bos = p;
      cs->max_bos = n;
   }
   struct pb_buffer_lean *ref = NULL;
   radeon_bo_reference(&cs->ws->base, &ref, buf);
   bo->cs_id = cs->id;
   bo->cs_index = cs->num_bos;
   cs->bos[cs->num_bos] = bo;
   cs->bo_hash[cs_bo_hash(bo)] = (int32_t)cs->num_bos;
   if (bo->initial_domain & RADEON_DOMAIN_VRAM)
      rcs->used_vram_kb += buf->size / 1024;
   else
      rcs->used_gart_kb += buf->size / 1024;
   return cs->num_bos++;
}

static bool cs_validate(struct radeon_cmdbuf *rcs) { return true; }

static bool
cs_check_space(struct radeon_cmdbuf *rcs, unsigned dw)
{
   uint64_t need = (uint64_t)rcs->current.cdw + dw;
   if (need <= rcs->current.max_dw)
      return true;
   if (need + CS_EPILOG_DW > CS_MAX_DW)
      return false; /* the caller flushes */
   unsigned n = MIN2(util_next_power_of_two64(need + CS_EPILOG_DW), CS_MAX_DW);
   uint32_t *p = REALLOC(rcs->current.buf, (rcs->current.max_dw + CS_EPILOG_DW) * 4, n * 4);
   if (!p)
      return false;
   rcs->current.buf = p;
   rcs->current.max_dw = n - CS_EPILOG_DW;
   return true;
}

static unsigned
cs_get_buffer_list(struct radeon_cmdbuf *rcs, struct radeon_bo_list_item *list)
{
   struct amdgpu_wddm_cs *cs = wcs(rcs);
   if (list) {
      for (unsigned i = 0; i < cs->num_bos; i++) {
         list[i].bo_size = cs->bos[i]->base.size;
         list[i].vm_address = cs->bos[i]->va;
         list[i].priority_usage = 0;
      }
   }
   return cs->num_bos;
}

static void
pad_ib(struct amdgpu_wddm_winsys *ws, struct radeon_cmdbuf *rcs)
{
   unsigned mask = ws->info.ip[AMD_IP_GFX].ib_pad_dw_mask;
   unsigned unaligned = rcs->current.cdw & mask;
   if (!unaligned)
      return;
   unsigned remaining = mask + 1 - unaligned;
   if (remaining == 1 && ws->info.gfx_ib_pad_with_type2) {
      rcs->current.buf[rcs->current.cdw++] = PKT2_NOP_PAD;
   } else {
      rcs->current.buf[rcs->current.cdw++] = PKT3(PKT3_NOP, remaining - 2, 0);
      rcs->current.cdw += remaining - 1; /* NOP body, contents ignored */
   }
}

/* Copies the CS into an IB BO (WC GTT) whose previous use has retired. */
static struct ib_slot *
get_ib_slot(struct amdgpu_wddm_cs *cs, unsigned bytes)
{
   struct radeon_winsys *rws = &cs->ws->base;
   struct ib_slot *s = &cs->slots[cs->next_slot];
   cs->next_slot = (cs->next_slot + 1) % IB_SLOTS;

   if (s->fence) {
      amdgpu_wddm_fence_wait(cs->ws, s->fence, OS_TIMEOUT_INFINITE);
      amdgpu_wddm_fence_ref(&s->fence, NULL);
   }
   if (s->bo && s->bo->size < bytes)
      radeon_bo_reference(rws, &s->bo, NULL);
   if (!s->bo) {
      uint64_t size = MAX2(util_next_power_of_two64(bytes), 64 * 1024);
      s->bo = rws->buffer_create(rws, size, 4096, RADEON_DOMAIN_GTT,
                                 RADEON_FLAG_GTT_WC | RADEON_FLAG_NO_INTERPROCESS_SHARING);
      if (!s->bo)
         return NULL;
      s->map = rws->buffer_map(rws, s->bo, NULL, PIPE_MAP_WRITE | PIPE_MAP_UNSYNCHRONIZED);
      if (!s->map) {
         radeon_bo_reference(rws, &s->bo, NULL);
         return NULL;
      }
   }
   return s;
}

static int
cs_flush(struct radeon_cmdbuf *rcs, unsigned flags, struct pipe_fence_handle **out_fence)
{
   struct amdgpu_wddm_cs *cs = wcs(rcs);
   struct amdgpu_wddm_winsys *ws = cs->ws;
   struct amdgpu_wddm_ctx *ctx = cs->ctx;
   struct amdgpu_wddm_fence *fence = NULL;
   int ret = 0;

   if (out_fence)
      *out_fence = NULL;

   if (rcs->current.cdw == 0 && !cs->next_fence) {
      /* Nothing to run: the last submit's fence stands for this flush. */
      if (out_fence && ctx->last_value) {
         fence = fence_create(ctx);
         if (fence) {
            fence->value = ctx->last_value;
            fence->submitted = true;
         }
         *out_fence = (struct pipe_fence_handle *)fence;
      }
      return 0;
   }

   if (cs->next_fence) {
      amdgpu_wddm_fence_ref(&fence, cs->next_fence);
      amdgpu_wddm_fence_ref(&cs->next_fence, NULL);
   } else {
      fence = fence_create(ctx);
      if (!fence) {
         ret = -1;
         goto done;
      }
   }

   if (rcs->current.cdw == 0) {
      /* A deferred fence with an empty CS: signal it without an IB. */
      rcs->current.buf[rcs->current.cdw++] = PKT3(PKT3_NOP, 0, 0);
      rcs->current.buf[rcs->current.cdw++] = 0;
   }
   pad_ib(ws, rcs);

   if (ctx->sw_status != PIPE_NO_RESET || (flags & RADEON_FLUSH_NOOP)) {
      /* Lost context or no-op flush: complete the fence without the GPU. */
      ret = ctx->sw_status != PIPE_NO_RESET ? -1 : 0;
      goto done_unsubmitted;
   }

   unsigned bytes = rcs->current.cdw * 4;
   struct ib_slot *slot = get_ib_slot(cs, bytes);
   if (!slot) {
      ret = -1;
      goto done_unsubmitted;
   }
   memcpy(slot->map, rcs->current.buf, bytes);
   uint64_t va = amdgpu_wddm_bo(slot->bo)->va;

   struct bc250_submit_blob blob;
   memset(&blob, 0, sizeof(blob));
   blob.magic = BC250_SUBMIT_MAGIC;
   blob.version = 1;
   blob.ip_type = BC250_IP_GFX; /* must equal the context's */
   blob.num_ibs = 1;
   blob.size = 40 + sizeof(struct bc250_ib_blob);
   blob.ib[0].va_start = va;
   blob.ib[0].ib_bytes = bytes;
   blob.ib[0].ip_type = BC250_IP_GFX;

   D3DKMT_SUBMITCOMMAND sc;
   memset(&sc, 0, sizeof(sc));
   sc.Commands = va;
   sc.CommandLength = bytes;
   sc.pPrivateDriverData = &blob;
   sc.PrivateDriverDataSize = blob.size;
   sc.BroadcastContextCount = 1;
   sc.BroadcastContext[0] = ctx->context;
   _mm_sfence(); /* the IB is in WC memory */
   const int64_t submit_t0 = os_time_get_nano();
   NTSTATUS st = ws->kmt.SubmitCommand(&sc);
   if (!NT_SUCCESS(st)) {
      fprintf(stderr, "amdgpu-wddm: SubmitCommand failed 0x%x (%u bytes)\n", (unsigned)st, bytes);
      ctx->sw_status = PIPE_UNKNOWN_CONTEXT_RESET;
      ret = -1;
      goto done_unsubmitted;
   }

   uint64_t value = ++ctx->last_value;
   D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMGPU2 sig = {
      .ObjectCount = 1,
      .ObjectHandleArray = &ctx->sync,
      .BroadcastContextCount = 1,
      .BroadcastContextArray = &ctx->context,
   };
   sig.MonitoredFenceValueArray = &value;
   st = ws->kmt.SignalSynchronizationObjectFromGpu2(&sig);
   if (!NT_SUCCESS(st)) {
      fprintf(stderr, "amdgpu-wddm: fence signal failed 0x%x\n", (unsigned)st);
      ctx->sw_status = PIPE_UNKNOWN_CONTEXT_RESET;
      ret = -1;
   }
   __atomic_fetch_add(&amdgpu_wddm_g_stats.submits, 1, __ATOMIC_RELAXED);
   amdgpu_wddm_stat_time(&amdgpu_wddm_g_stats.submit_us, &amdgpu_wddm_g_stats.submit_max_us,
                         (uint64_t)(os_time_get_nano() - submit_t0) / 1000);
   fence->value = value;
   fence->submitted = true;
   amdgpu_wddm_fence_ref(&slot->fence, fence);
   amdgpu_wddm_fence_ref(&amdgpu_wddm_bo(slot->bo)->last_fence, fence);
   for (unsigned i = 0; i < cs->num_bos; i++)
      amdgpu_wddm_fence_ref(&cs->bos[i]->last_fence, fence);
   goto done;

done_unsubmitted:
   /* Never left pending: a fence nobody will signal would hang its waiters. */
   if (fence) {
      fence->value = ctx->last_value;
      fence->submitted = true;
   }
done:
   cs_clear_buffers(cs);
   rcs->current.cdw = 0;
   rcs->used_vram_kb = rcs->used_gart_kb = 0;
   if (out_fence)
      *out_fence = (struct pipe_fence_handle *)fence;
   else
      amdgpu_wddm_fence_ref(&fence, NULL);
   return ret;
}

void
amdgpu_wddm_cs_flush_for_map(struct radeon_cmdbuf *rcs)
{
   struct amdgpu_wddm_cs *cs = wcs(rcs);
   if (cs->flush)
      cs->flush(cs->flush_ctx, RADEON_FLUSH_START_NEXT_GFX_IB_NOW, NULL);
   else
      cs_flush(rcs, 0, NULL);
}

static struct pipe_fence_handle *
cs_get_next_fence(struct radeon_cmdbuf *rcs)
{
   struct amdgpu_wddm_cs *cs = wcs(rcs);
   struct amdgpu_wddm_fence *f = NULL;
   if (!cs->next_fence)
      cs->next_fence = fence_create(cs->ctx);
   amdgpu_wddm_fence_ref(&f, cs->next_fence);
   return (struct pipe_fence_handle *)f;
}

static bool
cs_is_buffer_referenced(struct radeon_cmdbuf *rcs, struct pb_buffer_lean *buf, unsigned usage)
{
   return cs_lookup_buffer(rcs, buf) >= 0;
}

static bool
cs_request_feature(struct radeon_cmdbuf *rcs, enum radeon_feature_id fid, bool enable)
{
   return false;
}

static void
cs_sync_flush(struct radeon_cmdbuf *rcs)
{
   /* Flushes are synchronous up to the submit call. */
}

static void
cs_add_fence_dependency(struct radeon_cmdbuf *rcs, struct pipe_fence_handle *pf, uint64_t point)
{
   struct amdgpu_wddm_fence *f = (struct amdgpu_wddm_fence *)pf;
   struct amdgpu_wddm_cs *cs = wcs(rcs);
   /* One GFX queue per context: same-context fences are ordered already. Another context's:
    * TODO(M5) WaitForSynchronizationObjectFromGpu; a CPU wait is correct meanwhile. */
   if (f && f->ctx != cs->ctx)
      amdgpu_wddm_fence_wait(cs->ws, f, OS_TIMEOUT_INFINITE);
}

static void
cs_add_syncobj_signal(struct radeon_cmdbuf *rcs, struct pipe_fence_handle *fence, uint64_t point)
{
}

static enum amd_ip_type cs_get_ip_type(struct radeon_cmdbuf *rcs) { return wcs(rcs)->ip_type; }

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
   ws->base.fence_wait = ws_fence_wait;
   ws->base.fence_reference = ws_fence_reference;
   ws->base.semaphore_create = semaphore_create;
   ws->base.fence_import_syncobj = fence_import;
   ws->base.fence_import_sync_file = fence_import;
   ws->base.fence_export_sync_file = fence_export;
   ws->base.export_signalled_sync_file = export_signalled;
   ws->base.cs_is_secure = cs_is_secure;
   ws->base.cs_set_pstate = cs_set_pstate;
}
