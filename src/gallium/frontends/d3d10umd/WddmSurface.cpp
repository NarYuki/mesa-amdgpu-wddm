/*
 * Copyright © 2026 the ps4-uefi authors
 * SPDX-License-Identifier: MIT
 *
 * Runtime-owned surfaces for hardware screens (radeonsi on the WDDM winsys): primaries, shared
 * resources (DWM redirection surfaces) and the surfaces that DXGI presents. They are allocated
 * through the runtime's callbacks (pfnAllocateCb with the KMD's linear-surface contract, LB7A + E26R,
 * the same blobs the CPU UMD bc250d3d.dll sends), mapped into this process's GPU VA space with
 * pfnMapGpuVirtualAddressCb, made resident, and imported into the pipe_screen as linear textures
 * (amdgpu_wddm_import). Present then hands the allocation to pfnPresentCb, so the KMD's present
 * path (flip or blit) sees the surface the GPU rendered.
 */
#include "WddmSurface.h"

#include "Debug.h"
#include "Format.h"
#include "State.h"

#include "frontend/winsys_handle.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "util/box.h"
#include "util/format/u_format.h"
#include "util/os_time.h"
#include "util/u_inlines.h"

#include "amdgpu/wddm/amdgpu_wddm_public.h"

/* The KMD contract (bc250kmd wddm.c Bc250Lb7aAdmit). */
struct Lb7a {
   UINT magic, version, width, height, pitch, format;
   UINT64 size;
};
static_assert(sizeof(Lb7a) == 32, "LB7A ABI");
#define LB7A_MAGIC 0x4137424cu

struct E26r {
   UINT magic, version, shared, cpuAccessFlags; /* PRIMARY = 1, CPU_READ = 2 */
};
static_assert(sizeof(E26r) == 16, "E26R v2 ABI");
#define E26R_MAGIC 0x52363245u

#define LB7A_PITCH_ALIGN 256u

static UINT
DdiFormatOf(enum pipe_format f)
{
   switch (f) {
   case PIPE_FORMAT_B8G8R8A8_UNORM: return D3DDDIFMT_A8R8G8B8;
   case PIPE_FORMAT_B8G8R8X8_UNORM: return D3DDDIFMT_X8R8G8B8;
   case PIPE_FORMAT_R8G8B8A8_UNORM: return D3DDDIFMT_A8B8G8R8;
   default: return 0;
   }
}

static enum pipe_format
PipeFormatOf(UINT ddi, DXGI_FORMAT *dxgi)
{
   switch (ddi) {
   case D3DDDIFMT_A8R8G8B8: *dxgi = DXGI_FORMAT_B8G8R8A8_UNORM; return PIPE_FORMAT_B8G8R8A8_UNORM;
   case D3DDDIFMT_X8R8G8B8: *dxgi = DXGI_FORMAT_B8G8R8X8_UNORM; return PIPE_FORMAT_B8G8R8X8_UNORM;
   case D3DDDIFMT_A8B8G8R8: *dxgi = DXGI_FORMAT_R8G8B8A8_UNORM; return PIPE_FORMAT_R8G8B8A8_UNORM;
   default: *dxgi = DXGI_FORMAT_UNKNOWN; return PIPE_FORMAT_NONE;
   }
}

bool
WddmSurfacesEnabled(Device *device)
{
   static int forced = -1;
   if (forced < 0) {
      char v[16];
      DWORD n = GetEnvironmentVariableA("D3D10UMD_PRESENT", v, sizeof v);
      forced = (n && n < sizeof v && !_stricmp(v, "gdi")) ? 0 : 1;
   }
   const D3DDDI_DEVICECALLBACKS &k = device->KTCallbacks;
   return forced && !device->pipe->screen->flush_frontbuffer && k.pfnAllocateCb && k.pfnMapGpuVirtualAddressCb &&
          k.pfnMakeResidentCb && k.pfnCreatePagingQueueCb && k.pfnCreateContextVirtualCb;
}

bool
WddmSurfaceFormatSupported(enum pipe_format f)
{
   return DdiFormatOf(f) != 0;
}

static HRESULT
EnsurePagingQueue(Device *device)
{
   if (device->pagingQueue)
      return S_OK;
   D3DDDICB_CREATEPAGINGQUEUE q = {};
   q.Priority = D3DDDI_PAGINGQUEUE_PRIORITY_NORMAL;
   HRESULT hr = device->KTCallbacks.pfnCreatePagingQueueCb(device->hDevice, &q);
   DebugPrintf("wddm-surface: CreatePagingQueue %08lx\n", hr);
   if (FAILED(hr))
      return hr;
   device->pagingQueue = q.hPagingQueue;
   device->pagingFence = (volatile UINT64 *)q.FenceValueCPUVirtualAddress;
   return S_OK;
}

/* C:\ps4gpu-route\surface-trace exists when the process starts: every surface import and release goes to the
 * process's umd-errors file (the compositor has no environment of its own to set). Asked once a process. */
static bool
SurfaceTrace(void)
{
   static int on = -1;
   if (on < 0)
      on = getenv("PS4_SURFACE_TRACE") || GetFileAttributesA("C:\\ps4gpu-route\\surface-trace") != INVALID_FILE_ATTRIBUTES;
   return on > 0;
}

static HRESULT
WaitPaging(Device *device, UINT64 value)
{
   const int64_t end = os_time_get_nano() + 5ll * 1000 * 1000 * 1000;
   while (device->pagingFence && *device->pagingFence < value) {
      if (os_time_get_nano() > end)
         return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
      SwitchToThread();
   }
   return device->pagingFence ? S_OK : E_FAIL;
}

/* Map + resident + import of an allocation this device can use (its own or an opened one). */
static HRESULT
MapAndImport(Device *device, Resource *res, D3DKMT_HANDLE allocation, const Lb7a &lb, enum pipe_format format,
             const struct pipe_resource *templ_in)
{
   HRESULT hr = EnsurePagingQueue(device);
   if (FAILED(hr))
      return hr;

   const UINT64 bytes = (lb.size + 4095) & ~4095ull;
   D3DDDI_MAPGPUVIRTUALADDRESS map = {};
   map.hPagingQueue = device->pagingQueue;
   map.hAllocation = allocation;
   map.SizeInPages = bytes / 4096;
   map.Protection.Write = 1;
   hr = device->KTCallbacks.pfnMapGpuVirtualAddressCb(device->hDevice, &map);
   DebugPrintf("wddm-surface: MapGpuVa %08lx va %llx\n", hr, (unsigned long long)map.VirtualAddress);
   if (FAILED(hr) && hr != E_PENDING) {
      D3D10UmdErrorPrintf("surface import: MapGpuVirtualAddress %08lx (%llu bytes)\n", (unsigned long)hr, (unsigned long long)bytes);
      return hr;
   }
   UINT64 fence = map.PagingFenceValue;

   D3DDDI_MAKERESIDENT mr = {};
   mr.hPagingQueue = device->pagingQueue;
   mr.NumAllocations = 1;
   mr.AllocationList = &allocation;
   hr = device->KTCallbacks.pfnMakeResidentCb(device->hDevice, &mr);
   if (FAILED(hr) && hr != E_PENDING) {
      D3D10UmdErrorPrintf("surface import: MakeResident %08lx (%llu bytes)\n", (unsigned long)hr, (unsigned long long)bytes);
      return hr;
   }
   if (mr.PagingFenceValue > fence)
      fence = mr.PagingFenceValue;
   hr = WaitPaging(device, fence);
   if (FAILED(hr)) {
      D3D10UmdErrorPrintf("surface import: paging fence %llu: %08lx\n", (unsigned long long)fence, (unsigned long)hr);
      return hr;
   }

   struct amdgpu_wddm_import im = {};
   im.allocation = allocation;
   im.va = map.VirtualAddress;
   im.size = bytes;
   struct winsys_handle wh = {};
   wh.type = WINSYS_HANDLE_TYPE_D3D12_RES;
   wh.com_obj = &im;
   wh.stride = lb.pitch;
   wh.format = format;
   wh.size = bytes;

   struct pipe_resource templ;
   if (templ_in) {
      templ = *templ_in;
   } else {
      memset(&templ, 0, sizeof templ);
      templ.target = PIPE_TEXTURE_2D;
      templ.width0 = lb.width;
      templ.height0 = lb.height;
      templ.depth0 = 1;
      templ.array_size = 1;
      templ.bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW;
   }
   templ.format = format;
   templ.last_level = 0;
   templ.nr_samples = templ.nr_storage_samples = 0;
   templ.bind |= PIPE_BIND_SHARED | PIPE_BIND_DISPLAY_TARGET | PIPE_BIND_LINEAR;

   struct pipe_screen *screen = device->pipe->screen;
   struct pipe_resource *tex = screen->resource_from_handle(screen, &templ, &wh, 0);
   if (!tex) {
      D3D10UmdErrorPrintf("surface import: the screen refused %ux%u format %u pitch %u, %llu bytes at %llx\n", lb.width, lb.height,
                          (unsigned)format, lb.pitch, (unsigned long long)bytes, (unsigned long long)map.VirtualAddress);
      return E_OUTOFMEMORY;
   }

   if (res->wddmShared && device->numSharedTextures < ARRAY_SIZE(device->sharedTextures))
      device->sharedTextures[device->numSharedTextures++] = tex;
   if (SurfaceTrace())
      D3D10UmdErrorPrintf("TRACE import res %p alloc %x %ux%u bytes %llu owned %d shared %d va %llx\n", (void *)res, allocation,
                          lb.width, lb.height, (unsigned long long)bytes, (int)res->wddmOwned, (int)res->wddmShared,
                          (unsigned long long)map.VirtualAddress);
   res->wddmAllocation = allocation;
   res->wddmVa = map.VirtualAddress;
   res->wddmBytes = bytes;
   pipe_resource_reference(&res->wddmSurface, NULL);
   res->wddmSurface = tex;
   return S_OK;
}

HRESULT
WddmCreateSurface(Device *device, Resource *res, const struct pipe_resource *templ, bool primary, bool shared,
                  UINT vidpn)
{
   const UINT format = DdiFormatOf(templ->format);
   if (!format || templ->target != PIPE_TEXTURE_2D || templ->last_level || templ->array_size != 1)
      return E_NOTIMPL;
   if (!res->hRTResource)
      return E_INVALIDARG;
   const UINT w = templ->width0, h = templ->height0;
   if (!w || !h || w > 8192 || h > 8192)
      return E_INVALIDARG;

   Lb7a lb = {};
   lb.magic = LB7A_MAGIC;
   lb.version = 1;
   lb.width = w;
   lb.height = h;
   lb.pitch = (w * 4 + LB7A_PITCH_ALIGN - 1) & ~(LB7A_PITCH_ALIGN - 1);
   lb.format = format;
   lb.size = (UINT64)lb.pitch * ((h + 3u) & ~3u);

   D3DDDI_ALLOCATIONINFO2 info = {};
   info.pPrivateDriverData = &lb;
   info.PrivateDriverDataSize = sizeof lb;
   info.Flags.Primary = primary ? 1 : 0;
   info.VidPnSourceId = vidpn;
   /* No CPU_READ (2): that asks the KMD for cached system memory, which the CPU UMD wanted for its
    * CPU readers. Our surfaces are rendered and read by the GPU, and the KMD's present blit takes
    * its source only from contiguous VRAM ("blit skipped: source pages not contiguous VRAM"): an
    * app's window never reached DWM's redirection surface. */
   E26r group = {E26R_MAGIC, 2, shared ? 1u : 0u, primary ? 1u : 0u};
   D3DDDICB_ALLOCATE alloc = {};
   alloc.hResource = res->hRTResource;
   alloc.pPrivateDriverData = &group;
   alloc.PrivateDriverDataSize = sizeof group;
   alloc.NumAllocations = 1;
   alloc.pAllocationInfo2 = &info;
   HRESULT hr = device->KTCallbacks.pfnAllocateCb(device->hDevice, &alloc);
   DebugPrintf("wddm-surface: Allocate %ux%u fmt %u primary %u shared %u: %08lx alloc %x\n", w, h, format, primary,
               shared, hr, info.hAllocation);
   if (FAILED(hr)) {
      D3D10UmdErrorPrintf("runtime surface %ux%u fmt %u primary %u shared %u: pfnAllocateCb %08lx\n", w, h, format,
                          primary, shared, (unsigned long)hr);
      return hr;
   }
   res->wddmOwned = TRUE;
   res->wddmKmResource = alloc.hKMResource;
   res->wddmShared = shared;
   res->wddmPitch = lb.pitch;
   hr = MapAndImport(device, res, info.hAllocation, lb, templ->format, templ);
   if (FAILED(hr)) {
      D3D10UmdErrorPrintf("runtime surface %ux%u: map/import %08lx\n", w, h, (unsigned long)hr);
      WddmReleaseSurface(device, res);
   }
   return hr;
}

HRESULT
WddmOpenSurface(Device *device, Resource *res, const D3D10DDIARG_OPENRESOURCE *open)
{
   if (!open || open->NumAllocations != 1 || !open->pOpenAllocationInfo)
      return E_INVALIDARG;
   const D3DDDI_OPENALLOCATIONINFO &oi = open->pOpenAllocationInfo[0];
   if (!oi.pPrivateDriverData || oi.PrivateDriverDataSize < sizeof(Lb7a))
      return E_INVALIDARG;
   Lb7a lb;
   memcpy(&lb, oi.pPrivateDriverData, sizeof lb);
   DXGI_FORMAT dxgi;
   enum pipe_format format = PipeFormatOf(lb.format, &dxgi);
   if (lb.magic != LB7A_MAGIC || format == PIPE_FORMAT_NONE || !lb.width || !lb.height ||
       lb.pitch < lb.width * 4 || lb.size < (UINT64)lb.pitch * lb.height) {
      DebugPrintf("wddm-surface: OpenResource: not an LB7A surface this UMD reads (fmt %u)\n", lb.format);
      D3D10UmdErrorPrintf("OpenResource: not an LB7A surface this UMD reads (magic %08x fmt %u %ux%u)\n", lb.magic,
                          lb.format, lb.width, lb.height);
      return E_INVALIDARG;
   }
   res->Format = dxgi;
   res->MipLevels = 1;
   res->wddmOwned = FALSE;
   res->wddmShared = TRUE;
   res->wddmPitch = lb.pitch;
   HRESULT hr = MapAndImport(device, res, oi.hAllocation, lb, format, NULL);
   DebugPrintf("wddm-surface: OpenResource %ux%u alloc %x: %08lx\n", lb.width, lb.height, oi.hAllocation, hr);
   if (FAILED(hr))
      D3D10UmdErrorPrintf("OpenResource %ux%u alloc %x: %08lx\n", lb.width, lb.height, oi.hAllocation, (unsigned long)hr);
   return hr;
}

void
WddmReleaseSurface(Device *device, Resource *res)
{
   if (SurfaceTrace())
      D3D10UmdErrorPrintf("TRACE release res %p alloc %x bytes %llu owned %d shared %d refs %d\n", (void *)res,
                          res->wddmAllocation, (unsigned long long)res->wddmBytes, (int)res->wddmOwned, (int)res->wddmShared,
                          res->wddmSurface ? (int)res->wddmSurface->reference.count : -1);
   for (unsigned i = 0; i < device->numSharedTextures; i++)
      if (device->sharedTextures[i] == res->wddmSurface) {
         device->sharedTextures[i] = device->sharedTextures[--device->numSharedTextures];
         break;
      }
   /* The GPU may still be told to use this surface: draws that the context has not submitted yet, and
    * submitted jobs that have not run. The imported buffer does not own the mapping (the winsys frees an
    * imported buffer's record and nothing else), so freeing the address range here took the pages away
    * under those jobs: the job faulted in the GPU's memory controller (VM fault at an address VidMm had
    * assigned, below the winsys heap) and the engine never came back (VIDEO_TDR_FAILURE under Minecraft,
    * osu! and a browser, 2026-12-05; the compositor releases a window's surface whenever a window closes
    * or is resized, the window bridge whenever its window is). So everything that can name the surface is
    * submitted and finished first. A surface is released when a window goes, not once a frame. */
   if (res->wddmVa && device->pipe) {
      struct pipe_context *pipe = device->pipe;
      struct pipe_fence_handle *fence = NULL;
      pipe->flush(pipe, &fence, 0);
      if (fence) {
         if (!pipe->screen->fence_finish(pipe->screen, NULL, fence, 2000ull * 1000 * 1000))
            D3D10UmdErrorPrintf("ReleaseSurface: the work on a surface did not end in 2 s, its address is freed anyway\n");
         pipe->screen->fence_reference(pipe->screen, &fence, NULL);
      }
   }
   pipe_resource_reference(&res->wddmSurface, NULL);
   /* MapAndImport made the allocation resident on this device, and that is a reference of its own: it is given
    * back first, as the winsys does for its own buffers (Evict, FreeGpuVirtualAddress, destroy). Without it an
    * allocation the compositor had opened from a window's process stayed committed in the compositor's name after
    * the window and its process were gone (1.3 to 1.5 MiB a 640x480 window, measured 2026-12-05). */
   if (res->wddmAllocation && device->KTCallbacks.pfnEvictCb) {
      D3DDDICB_EVICT ev = {};
      D3DKMT_HANDLE handle = res->wddmAllocation;
      ev.NumAllocations = 1;
      ev.AllocationList = &handle;
      HRESULT hr = device->KTCallbacks.pfnEvictCb(device->hDevice, &ev);
      (void)hr;   /* refused for a primary; the deallocation below is what gives that one back */
   }
   if (res->wddmVa && device->KTCallbacks.pfnFreeGpuVirtualAddressCb) {
      D3DDDICB_FREEGPUVIRTUALADDRESS f = {};
      f.BaseAddress = res->wddmVa;
      f.Size = res->wddmBytes;
      device->KTCallbacks.pfnFreeGpuVirtualAddressCb(device->hDevice, &f);
   }
   /* An allocation this UMD made with pfnAllocateCb is this UMD's to give back, also when it belongs to a runtime
    * resource: the runtime destroys its resource object and does not deallocate for the driver. Without this every
    * surface stayed committed until its device went, and the compositor's device never goes: dwm.exe's dedicated
    * memory grew by one 1920x1080 primary (8 MiB) with every window that came and went (132 -> 173 -> 179 MiB over
    * eight short test windows, measured 2026-12-05) until the local segment was full, and then the compositor
    * exited with 0xC00001AD or an application's picture stopped. A surface opened from another process
    * (wddmOwned FALSE) is the runtime's to close. */
   /* An opened surface as well: the eviction above is refused for a primary (88760870), so the residency this
    * device took at the import stayed, and with it the allocation, after its owner was gone: one 1920x1080 primary
    * (8 MiB) for every exclusive fullscreen session and the buffers of every flip-model swap chain stayed in the
    * compositor's name. Deallocating the opened resource closes this device's handle, residency included. */
   if (device->KTCallbacks.pfnDeallocateCb && (res->hRTResource || res->wddmAllocation)) {
      D3DDDICB_DEALLOCATE d = {};
      D3DKMT_HANDLE handle = res->wddmAllocation;
      if (res->hRTResource) {
         d.hResource = res->hRTResource;       /* every allocation of the runtime's resource */
      } else {
         d.NumAllocations = 1;
         d.HandleList = &handle;
      }
      HRESULT hr = device->KTCallbacks.pfnDeallocateCb(device->hDevice, &d);
      if (FAILED(hr) && res->wddmOwned)
         D3D10UmdErrorPrintf("ReleaseSurface: pfnDeallocateCb %08lx (resource %x allocation %x)\n", (unsigned long)hr,
                             res->wddmKmResource, res->wddmAllocation);
   }
   res->wddmOwned = FALSE;
   res->wddmKmResource = 0;
   res->wddmVa = 0;
   res->wddmAllocation = 0;
}

HRESULT
WddmPresent(Device *device, Resource *src, Resource *dst, void *dxgi_context, UINT flags)
{
   struct pipe_context *pipe = device->pipe;
   struct pipe_resource *s = src->resource;

   /* The presented surface: the resource itself when it is runtime-owned, else a runtime-owned
    * copy target made once and filled by a GPU blit per present. */
   if (!src->wddmSurface) {
      if (!WddmSurfaceFormatSupported(s->format))
         return E_NOTIMPL;
      HRESULT hr = WddmCreateSurface(device, src, s, false, false, 0);
      if (FAILED(hr))
         return hr;
   }
   if (src->wddmSurface != src->resource) {
      struct pipe_blit_info b;
      memset(&b, 0, sizeof b);
      b.src.resource = s;
      b.src.format = s->format;
      u_box_2d(0, 0, s->width0, s->height0, &b.src.box);
      b.dst.resource = src->wddmSurface;
      b.dst.format = src->wddmSurface->format;
      u_box_2d(0, 0, s->width0, s->height0, &b.dst.box);
      b.mask = PIPE_MASK_RGBA;
      b.filter = PIPE_TEX_FILTER_NEAREST;
      pipe->blit(pipe, &b);
   }
   if (dst && !dst->wddmSurface && dst->resource) {
      HRESULT hr = WddmCreateSurface(device, dst, dst->resource, false, false, 0);
      if (FAILED(hr))
         return hr;
   }

   /* The KMD's present reads the allocation on its own engine: finish the GPU work first. */
   const int64_t t0 = os_time_get_nano();
   struct pipe_fence_handle *fence = NULL;
   pipe->flush(pipe, &fence, 0);
   bool done = !fence || pipe->screen->fence_finish(pipe->screen, NULL, fence, 2000ull * 1000 * 1000);
   pipe->screen->fence_reference(pipe->screen, &fence, NULL);
   device->stats.presentCopyTicks += os_time_get_nano() - t0;
   device->sharedDirty = FALSE; /* everything submitted so far is finished */
   static int64_t perf_last;
   const int64_t perf_now = os_time_get_nano();
   if (!perf_last)
      perf_last = perf_now;
   if ((++device->stats.presents % 60 == 0 || perf_now - perf_last > 10ll * 1000 * 1000 * 1000) &&
       (D3D10UmdPerfActive() || D3D10UmdTraceActive())) {
      const double n = (double)(device->stats.presents % 60 ? device->stats.presents % 60 : 60);
      perf_last = perf_now;
      {
         struct amdgpu_wddm_stats w;
         amdgpu_wddm_stats_take(&w);
         const double secs = device->stats.windowStart ? (perf_now - device->stats.windowStart) / 1e9 : 0;
         D3D10UmdPerfPrintf("perf: %.1f s, %.1f presents/s; pfnPresentCb %.2f ms/present; winsys: %llu submits (avg %llu us, "
                     "max %llu us), %llu fence waits (avg %llu us, max %llu us), %llu map waits (%llu us total), "
                     "%llu kernel BO creates, %llu BO cache hits\n",
                     secs, secs > 0 ? n / secs : 0.0, device->stats.presentCbTicks / n / 1e6,
                     (unsigned long long)w.submits, (unsigned long long)(w.submits ? w.submit_us / w.submits : 0),
                     (unsigned long long)w.submit_max_us, (unsigned long long)w.fence_waits,
                     (unsigned long long)(w.fence_waits ? w.fence_wait_us / w.fence_waits : 0),
                     (unsigned long long)w.fence_wait_max_us, (unsigned long long)w.map_waits,
                     (unsigned long long)w.map_wait_us, (unsigned long long)w.bo_kernel_creates,
                     (unsigned long long)w.bo_cache_hits);
      }
      D3D10UmdPerfPrintf("perf: last %.0f presents: per frame %.1f draws, %.1f flushes (%.2f waited), cb0 %.1f memcpy / %.1f gpu "
                  "copies, %.2f ms waiting in Flush, %.2f ms present blit+wait\n",
                  n, device->stats.draws / n, device->stats.flushes / n, device->stats.flushWaits / n,
                  device->stats.cb0Uploads / n, device->stats.cb0GpuCopies / n, device->stats.waitTicks / n / 1e6,
                  device->stats.presentCopyTicks / n / 1e6);
      /* What this device sees in the shared surfaces it opened (DWM: the apps' buffers). */
      for (unsigned k = 0; D3D10UmdTraceActive() && k < device->numSharedTextures && k < 8; k++) {
         struct pipe_resource *t = device->sharedTextures[k];
         struct pipe_box b;
         u_box_2d(t->width0 / 2, t->height0 / 2, 1, 1, &b);
         struct pipe_transfer *x = NULL;
         uint32_t c = 0xdeadbeef;
         const void *m = pipe->texture_map(pipe, t, 0, PIPE_MAP_READ, &b, &x);
         if (m) {
            memcpy(&c, m, 4);
            pipe->texture_unmap(pipe, x);
         }
         DebugPrintf("perf: shared surface %u: %ux%u %s centre %08x\n", k, t->width0, t->height0,
                     util_format_short_name(t->format), c);
      }
      const UINT64 presents = device->stats.presents;
      memset(&device->stats, 0, sizeof device->stats);
      device->stats.presents = presents;
      device->stats.windowStart = perf_now;
   }
   if (!done) {
      D3D10UmdErrorPrintf("present: the GPU did not finish within 2 s: DXGI_ERROR_DEVICE_HUNG\n");
      return DXGI_ERROR_DEVICE_HUNG;
   }

   if (!device->hContext) {
      D3DDDICB_CREATECONTEXTVIRTUAL c = {};
      c.EngineAffinity = 1;
      HRESULT hr = device->KTCallbacks.pfnCreateContextVirtualCb(device->hDevice, &c);
      DebugPrintf("wddm-surface: runtime CreateContextVirtual %08lx\n", hr);
      if (FAILED(hr))
         return hr;
      device->hContext = c.hContext;
   }

   /* Diagnostic for the black desktop: compare the presented surface's centre pixel as the GPU
    * sees it (through radeonsi's VA mapping) with what the CPU sees through the KMD's own mapping
    * of the allocation (pfnLock2Cb, the segment the KMD's present path reads). Different values
    * mean the GPU's page tables point somewhere else than the allocation. First 3 presents, then
    * every 300th. */
   static unsigned diag_count;
   if ((diag_count < 20 || diag_count % 300 == 0) && D3D10UmdTraceActive() && src->wddmSurface) {
      struct pipe_resource *t = src->wddmSurface;
      const unsigned cx = t->width0 / 2, cy = t->height0 / 2;
      uint32_t gpu = 0xdeadbeef, cpu = 0xdeadbeef;
      struct pipe_box box;
      u_box_2d(cx, cy, 1, 1, &box);
      struct pipe_transfer *xfer = NULL;
      const void *m = pipe->texture_map(pipe, t, 0, PIPE_MAP_READ, &box, &xfer);
      if (m) {
         memcpy(&gpu, m, 4);
         pipe->texture_unmap(pipe, xfer);
      }
      D3DDDICB_LOCK2 lock = {};
      lock.hAllocation = src->wddmAllocation;
      HRESULT lhr = device->KTCallbacks.pfnLock2Cb && src->wddmPitch
                       ? device->KTCallbacks.pfnLock2Cb(device->hDevice, &lock) : E_NOTIMPL;
      if (SUCCEEDED(lhr) && lock.pData) {
         memcpy(&cpu, (const uint8_t *)lock.pData + (size_t)cy * src->wddmPitch + cx * 4, 4);
         D3DDDICB_UNLOCK2 un = {};
         un.hAllocation = src->wddmAllocation;
         device->KTCallbacks.pfnUnlock2Cb(device->hDevice, &un);
      }
      DebugPrintf("wddm-surface: present #%u alloc %x centre: gpu view %08x, cpu view (Lock2 %08lx) %08x%s\n",
                  diag_count, src->wddmAllocation, gpu, lhr, cpu,
                  gpu != cpu && SUCCEEDED(lhr) ? "  <-- MISMATCH: GPU writes do not reach the allocation" : "");
   }
   diag_count++;

   DXGIDDICB_PRESENT p = {};
   p.hSrcAllocation = src->wddmAllocation;
   p.hDstAllocation = dst ? dst->wddmAllocation : 0;
   p.hContext = device->hContext;
   p.pDXGIContext = dxgi_context;
   const int64_t cb_t0 = os_time_get_nano();
   HRESULT hr = device->pDXGIBaseCallbacks->pfnPresentCb(device->hDevice, &p);
   device->stats.presentCbTicks += os_time_get_nano() - cb_t0;
   if (FAILED(hr))
      D3D10UmdErrorPrintf("pfnPresentCb %08lx (src alloc %x, dst alloc %x)\n", (unsigned long)hr, p.hSrcAllocation,
                          p.hDstAllocation);
   /* One line per present in the D3D10UMD trace: which allocation went to the KMD, whether it is
    * the resource's own storage (primary/shared) or its copy, and the format/size. */
   DebugPrintf("wddm-surface: present flags %x src alloc %x va %llx (%s%s, %ux%u fmt %s) dst alloc %x: %08lx\n",
               flags, src->wddmAllocation, (unsigned long long)src->wddmVa,
               src->wddmSurface == src->resource ? "own storage" : "copy", src->wddmShared ? ", shared" : "",
               s->width0, s->height0, util_format_short_name(s->format), p.hDstAllocation, hr);
   return hr;
}
