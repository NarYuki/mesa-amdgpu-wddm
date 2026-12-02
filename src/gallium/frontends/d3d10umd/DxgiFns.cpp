/**************************************************************************
 *
 * Copyright 2012-2021 VMware, Inc.
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sub license, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT. IN NO EVENT SHALL
 * THE COPYRIGHT HOLDERS, AUTHORS AND/OR ITS SUPPLIERS BE LIABLE FOR ANY CLAIM,
 * DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
 * OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
 * USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial portions
 * of the Software.
 *
 **************************************************************************/

/*
 * DxgiFns.cpp --
 *    DXGI related functions.
 */

#include <stdio.h>

#include "DxgiFns.h"
#include "Format.h"
#include "State.h"

#include "Debug.h"
#ifdef D3D10UMD_HW_SCREEN
#include "WddmSurface.h"
#include "WindowBridge.h"
#ifdef D3D10UMD_HW_SCREEN
#include "frontend/winsys_handle.h"
#include "amdgpu/wddm/amdgpu_wddm_public.h"
#endif
#endif

#include "util/box.h"
#include "util/u_math.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"

#include "util/format/u_format.h"


/*
 * ----------------------------------------------------------------------
 *
 * _Present --
 *
 *    This is turned into kernel callbacks rather than directly emitted
 *    as fifo packets.
 *
 * ----------------------------------------------------------------------
 */

/*
 * Present for screens without flush_frontbuffer (hardware drivers such as radeonsi on WDDM): read the
 * surface back through texture_map and StretchDIBits it into the window that the DXGI context names
 * (the same D3DKMT_PRESENT the GDI software winsys draws into). Correct but CPU-bound; the GPU path
 * into the runtime's allocations (pfnPresentCb) replaces it later.
 * Copyright (c) 2026 the ps4-uefi authors, MIT (this function and its helper).
 */
static HRESULT
PresentByGdi(struct Device *device, struct pipe_resource *res, void *dxgi_context)
{
   struct pipe_context *pipe = device->pipe;
   D3DKMT_PRESENT *kmt = (D3DKMT_PRESENT *)dxgi_context;
   HWND hwnd = kmt ? kmt->hWindow : NULL;
   if (!res || !hwnd)
      return S_OK;

   const enum pipe_format f = res->format;
   const bool bgra = f == PIPE_FORMAT_B8G8R8A8_UNORM || f == PIPE_FORMAT_B8G8R8X8_UNORM ||
                     f == PIPE_FORMAT_B8G8R8A8_SRGB || f == PIPE_FORMAT_B8G8R8X8_SRGB;
   const bool rgba = f == PIPE_FORMAT_R8G8B8A8_UNORM || f == PIPE_FORMAT_R8G8B8X8_UNORM ||
                     f == PIPE_FORMAT_R8G8B8A8_SRGB;
   if (!bgra && !rgba) {
      LOG_UNSUPPORTED(true);
      return S_OK;
   }

   const unsigned w = res->width0, h = res->height0;
   struct pipe_box box;
   u_box_2d(0, 0, w, h, &box);
   /* Read through a staging texture in system memory: a GPU copy, then a cached read. The back buffer of a
    * hardware screen is in VRAM, and a CPU read of VRAM is very slow on the PS4 (about 3 MB/s). */
   static struct pipe_resource *staging;
   struct pipe_resource *from = res;
   if (!pipe->screen->flush_frontbuffer) {
      if (staging && (staging->width0 != w || staging->height0 != h || staging->format != f ||
                      staging->screen != pipe->screen))
         pipe_resource_reference(&staging, NULL);
      if (!staging) {
         struct pipe_resource t;
         memset(&t, 0, sizeof t);
         t.target = PIPE_TEXTURE_2D;
         t.format = f;
         t.width0 = w;
         t.height0 = h;
         t.depth0 = 1;
         t.array_size = 1;
         t.usage = PIPE_USAGE_STAGING;
         staging = pipe->screen->resource_create(pipe->screen, &t);
      }
      if (staging) {
         pipe->resource_copy_region(pipe, staging, 0, 0, 0, 0, res, 0, &box);
         from = staging;
      }
   }
   struct pipe_transfer *xfer = NULL;
   const uint8_t *map = (const uint8_t *)pipe->texture_map(pipe, from, 0, PIPE_MAP_READ, &box, &xfer);
   if (!map)
      return E_OUTOFMEMORY;

   uint32_t *bits = (uint32_t *)malloc((size_t)w * h * 4);
   if (bits) {
      for (unsigned y = 0; y < h; y++) {
         const uint32_t *row = (const uint32_t *)(map + (size_t)y * xfer->stride);
         uint32_t *dst = bits + (size_t)y * w;
         if (bgra) {
            memcpy(dst, row, w * 4);
         } else {
            for (unsigned x = 0; x < w; x++) {
               uint32_t p = row[x];
               dst[x] = (p & 0xff00ff00u) | ((p & 0xffu) << 16) | ((p >> 16) & 0xffu);
            }
         }
      }
   }
   pipe->texture_unmap(pipe, xfer);
   if (!bits)
      return E_OUTOFMEMORY;

   BITMAPINFO bmi;
   memset(&bmi, 0, sizeof bmi);
   bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
   bmi.bmiHeader.biWidth = (LONG)w;
   bmi.bmiHeader.biHeight = -(LONG)h; /* top-down */
   bmi.bmiHeader.biPlanes = 1;
   bmi.bmiHeader.biBitCount = 32;
   bmi.bmiHeader.biCompression = BI_RGB;

   RECT rc;
   HDC hdc = GetDC(hwnd);
   if (hdc) {
      if (!GetClientRect(hwnd, &rc) || rc.right <= rc.left || rc.bottom <= rc.top)
         SetRect(&rc, 0, 0, (int)w, (int)h);
      StretchDIBits(hdc, 0, 0, rc.right - rc.left, rc.bottom - rc.top, 0, 0, (int)w, (int)h, bits, &bmi,
                    DIB_RGB_COLORS, SRCCOPY);
      ReleaseDC(hwnd, hdc);
   }
   free(bits);
   return S_OK;
}

#ifdef D3D10UMD_HW_SCREEN
/* The stage: a texture of this screen that holds the newest frame of a window present until the bridge device's
 * Present has copied it into its back buffer. The application's thread fills it (a GPU blit in its own context)
 * and goes on; the bridge's thread reads it. Both hold a reference taken under the lock. */
static struct pipe_resource *g_bridgeStage;
static SRWLOCK g_bridgeStageLock = SRWLOCK_INIT;

/* A present that names a window, on the GPU (WindowBridge.h): the frame goes into the stage by a blit, the
 * application's commands are submitted, and the bridge's swap chain presents it afterwards on its own thread
 * (never during this call: see WindowBridge.cpp on overlays). */
static HRESULT
PresentByBridge(struct Device *device, struct pipe_resource *res, HWND hwnd, UINT interval)
{
   struct pipe_context *pipe = device->pipe;
   struct pipe_screen *screen = pipe->screen;
   const enum pipe_format f = res->format;
   if (f != PIPE_FORMAT_B8G8R8A8_UNORM && f != PIPE_FORMAT_B8G8R8X8_UNORM && f != PIPE_FORMAT_B8G8R8A8_SRGB &&
       f != PIPE_FORMAT_B8G8R8X8_SRGB && f != PIPE_FORMAT_R8G8B8A8_UNORM && f != PIPE_FORMAT_R8G8B8X8_UNORM &&
       f != PIPE_FORMAT_R8G8B8A8_SRGB && f != PIPE_FORMAT_R10G10B10A2_UNORM && f != PIPE_FORMAT_R16G16B16A16_FLOAT)
      return E_NOTIMPL;

   AcquireSRWLockExclusive(&g_bridgeStageLock);
   if (g_bridgeStage && (g_bridgeStage->width0 != res->width0 || g_bridgeStage->height0 != res->height0 ||
                         g_bridgeStage->screen != screen))
      pipe_resource_reference(&g_bridgeStage, NULL);
   if (!g_bridgeStage) {
      struct pipe_resource t;
      memset(&t, 0, sizeof t);
      t.target = PIPE_TEXTURE_2D;
      t.format = PIPE_FORMAT_B8G8R8A8_UNORM;
      t.width0 = res->width0;
      t.height0 = res->height0;
      t.depth0 = 1;
      t.array_size = 1;
      t.bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW;
      g_bridgeStage = screen->resource_create(screen, &t);
   }
   struct pipe_resource *stage = NULL;
   pipe_resource_reference(&stage, g_bridgeStage);
   ReleaseSRWLockExclusive(&g_bridgeStageLock);
   if (!stage)
      return E_OUTOFMEMORY;

   /* The bytes as they are: an sRGB surface is copied as its UNORM twin, as a classic swap chain shows them. */
   struct pipe_blit_info b;
   memset(&b, 0, sizeof b);
   b.src.resource = res;
   b.src.format = util_format_linear(res->format);
   u_box_2d(0, 0, res->width0, res->height0, &b.src.box);
   b.dst.resource = stage;
   b.dst.format = stage->format;
   u_box_2d(0, 0, stage->width0, stage->height0, &b.dst.box);
   b.mask = PIPE_MASK_RGBA;
   b.filter = PIPE_TEX_FILTER_NEAREST;
   pipe->blit(pipe, &b);
   pipe->flush(pipe, NULL, 0);
   device->sharedDirty = FALSE;
   pipe_resource_reference(&stage, NULL);

   HRESULT hr = (HRESULT)WindowBridgePresentAsync(hwnd, res->width0, res->height0);
   if (SUCCEEDED(hr))
      WindowBridgePace(interval);
   return hr;
}
#endif

HRESULT APIENTRY
_Present(DXGI_DDI_ARG_PRESENT *pPresentData)
{

   LOG_ENTRYPOINT();

   struct Device *device = CastDevice(pPresentData->hDevice);
   Resource *pSrcResource = CastResource(pPresentData->hSurfaceToPresent);
   struct pipe_screen *screen = device->pipe->screen;

#ifdef D3D10UMD_HW_SCREEN
   /* The bridge device: the frame is another device's surface (same screen), copied here on the GPU. The copy keeps
    * the bytes as they are (an sRGB surface is copied as its UNORM twin: the window showed them unconverted before,
    * and so does a classic swap chain). */
   /* The bridge device: the frame is the stage (a D3D application's, same screen) or a surface of another driver
    * in this process named by its address (Vulkan). Copied here on the GPU into this swap chain's back buffer. */
   struct pipe_resource *bridge_from = NULL, *bridge_stage = NULL;
   if (device->windowBridge && !WindowBridgeParkedFrame()) {
      AcquireSRWLockShared(&g_bridgeStageLock);
      pipe_resource_reference(&bridge_stage, g_bridgeStage);
      ReleaseSRWLockShared(&g_bridgeStageLock);
      bridge_from = bridge_stage && bridge_stage->screen == screen ? bridge_stage : NULL;
   }
   if (device->windowBridge && !bridge_from) {
      /* A frame of another driver in this process (Vulkan), named by its GPU virtual address: wrapped once as a
       * linear texture of this screen (the winsys neither owns nor frees it) and kept for the next frames of the
       * same swap chain image. */
      const struct WindowBridgeFrame *frame = WindowBridgeParkedFrame();
      static struct { struct WindowBridgeFrame key; struct pipe_resource *tex; } cache[8];
      static unsigned next;
      for (unsigned i = 0; frame && i < ARRAY_SIZE(cache); i++)
         if (cache[i].tex && !memcmp(&cache[i].key, frame, sizeof *frame) && cache[i].tex->screen == screen)
            bridge_from = cache[i].tex;
      if (frame && !bridge_from) {
         struct amdgpu_wddm_import im = {};
         im.va = frame->va;
         im.size = ((UINT64)frame->pitch * frame->height + 4095) & ~4095ull;
         struct winsys_handle wh = {};
         wh.type = WINSYS_HANDLE_TYPE_D3D12_RES;
         wh.com_obj = &im;
         wh.stride = frame->pitch;
         wh.format = frame->format ? PIPE_FORMAT_R8G8B8A8_UNORM : PIPE_FORMAT_B8G8R8A8_UNORM;
         wh.size = im.size;
         struct pipe_resource templ;
         memset(&templ, 0, sizeof templ);
         templ.target = PIPE_TEXTURE_2D;
         templ.format = (enum pipe_format)wh.format;
         templ.width0 = frame->width;
         templ.height0 = frame->height;
         templ.depth0 = 1;
         templ.array_size = 1;
         templ.bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_SHARED | PIPE_BIND_LINEAR;
         struct pipe_resource *tex = screen->resource_from_handle(screen, &templ, &wh, 0);
         if (tex) {
            const unsigned slot = next++ % ARRAY_SIZE(cache);
            pipe_resource_reference(&cache[slot].tex, NULL);
            cache[slot].key = *frame;
            cache[slot].tex = tex;
            bridge_from = tex;
         } else {
            D3D10UmdErrorPrintf("window bridge: no texture for va %llx %ux%u pitch %u\n", frame->va, frame->width,
                                frame->height, frame->pitch);
         }
      }
   }
   if (device->windowBridge && bridge_from && pSrcResource && pSrcResource->resource) {
      struct pipe_resource *from = bridge_from, *to = pSrcResource->resource;
      struct pipe_blit_info b;
      memset(&b, 0, sizeof b);
      b.src.resource = from;
      b.src.format = util_format_linear(from->format);
      u_box_2d(0, 0, from->width0, from->height0, &b.src.box);
      b.dst.resource = to;
      b.dst.format = util_format_linear(to->format);
      u_box_2d(0, 0, to->width0, to->height0, &b.dst.box);
      b.mask = PIPE_MASK_RGBA;
      b.filter = PIPE_TEX_FILTER_NEAREST;
      device->pipe->blit(device->pipe, &b);
   }
   pipe_resource_reference(&bridge_stage, NULL);
#endif

#ifdef D3D10UMD_HW_SCREEN
   /* A present that names a window (a classic HWND swap chain): dxgkrnl refuses it on this adapter while DWM owns
    * the source (STATUS_GRAPHICS_VIDPN_SOURCE_IN_USE on every frame, seen in the DxgKrnl ETW Present events,
    * 2026-12-02) and pfnPresentCb still returns S_OK, so the window stayed empty. Those go to the window by GDI
    * until redirected presents work; composition and flip-model presents (no window) take the runtime path. */
   const D3DKMT_PRESENT *kmt_present = (const D3DKMT_PRESENT *)pPresentData->pDXGIContext;
   /* A present that names a window is a blt-model chain (a flip-model chain has no window here: it is bound to a
    * composition surface). With redirection on (CreateDevice answers S_OK) dxgkrnl admits it, but copies the frame
    * on the CPU out of the VRAM back buffer into the window's system-memory redirection surface: 78 ms for 1280x720
    * (ETW: VIDMM_BEGINCPUACCESS_WAIT inside DxgkPresent, 2026-12-02). So these go through the window bridge, which
    * keeps the frame on the GPU (one blit into a composition swap chain, then a flip). D3D10UMD_WINDOW_PRESENT =
    * runtime (dxgkrnl's CPU copy) or gdi (the UMD's own readback) are the older ways; both are also the fallbacks. */
   static int window_mode = -1;      /* 0 bridge, 1 runtime, 2 gdi */
   if (window_mode < 0) {
      char v[16];
      DWORD n = GetEnvironmentVariableA("D3D10UMD_WINDOW_PRESENT", v, sizeof v);
      window_mode = !(n && n < sizeof v) ? 0 : !strcmp(v, "runtime") ? 1 : !strcmp(v, "gdi") ? 2 : 0;
   }
   /* Only a Blt: a flip-model chain can name its window too (Unity's does, with a frame-latency waitable object),
    * and that one must be flipped by the runtime, or DXGI never signals the waitable and the application stops
    * after the frames its latency allows (Muse Dash: two presents, then nothing, 2026-12-02). */
   const bool to_window = kmt_present && kmt_present->hWindow != NULL && !device->windowBridge &&
                          kmt_present->Flags.Blt && !kmt_present->Flags.RedirectedFlip && !kmt_present->Flags.Flip;
   {
      static unsigned said;
      if (kmt_present && said < 4 && D3D10UmdTraceActive()) {
         said++;
         DebugPrintf("_Present: window %p KMT flags %08x DDI flags %x interval %u -> %s\n", (void *)kmt_present->hWindow,
                     kmt_present->Flags.Value, pPresentData->Flags.Value, (unsigned)pPresentData->FlipInterval,
                     to_window ? "window present" : "runtime");
      }
   }
   if (to_window && window_mode == 0 && pSrcResource && pSrcResource->resource && WddmSurfacesEnabled(device)) {
      static bool bridge_failed;
      if (!bridge_failed) {
         /* A sync interval is not paced here: DXGI does that itself, on the token below. */
         HRESULT hr = PresentByBridge(device, pSrcResource->resource, kmt_present->hWindow, 0);
         if (SUCCEEDED(hr)) {
            /* The frame is on its way through the bridge, but DXGI still owes DWM a present of this chain: with
             * a sync interval it waits, after this call, for the present it believes was queued, and an
             * application that presents with interval 1 never came back from its second Present (Unity, Muse
             * Dash, 2026-12-02; a benchmark with interval 0 never showed it). So the runtime present is made too,
             * cut down to one pixel: dxgkrnl queues its token (its CPU copy of a window present is then one
             * pixel, under the bridge's visual), and DXGI's wait ends when DWM takes it. */
            if (pPresentData->FlipInterval != 0) {
               D3DKMT_PRESENT *kp = (D3DKMT_PRESENT *)pPresentData->pDXGIContext;
               static const RECT one = {0, 0, 1, 1};
               const D3DKMT_PRESENT saved = *kp;
               kp->SrcRect = one;
               kp->DstRect = one;
               kp->SubRectCnt = 1;
               kp->pSrcSubRects = &one;
               kp->Flags.SrcRectValid = 1;
               kp->Flags.DstRectValid = 1;
               HRESULT token = WddmPresent(device, pSrcResource, CastResource(pPresentData->hDstResource),
                                           pPresentData->pDXGIContext, pPresentData->Flags.Value);
               kp->SrcRect = saved.SrcRect;
               kp->DstRect = saved.DstRect;
               kp->SubRectCnt = saved.SubRectCnt;
               kp->pSrcSubRects = saved.pSrcSubRects;
               kp->Flags = saved.Flags;
               if (FAILED(token)) {
                  static bool said_token;
                  if (!said_token) {
                     said_token = true;
                     D3D10UmdErrorPrintf("_Present: the one-pixel runtime present under the bridge: %08lx\n",
                                         (unsigned long)token);
                  }
                  WindowBridgePace(pPresentData->FlipInterval);
               }
            }
            return S_OK;
         }
         bridge_failed = true;
         D3D10UmdErrorPrintf("_Present: window bridge %08lx, window presents take the runtime path from now on\n",
                             (unsigned long)hr);
      }
   }
   const bool to_gdi = to_window && window_mode == 2;
   if (!screen->flush_frontbuffer && pSrcResource && pSrcResource->resource && WddmSurfacesEnabled(device) && !to_gdi) {
      HRESULT hr = WddmPresent(device, pSrcResource, CastResource(pPresentData->hDstResource),
                               pPresentData->pDXGIContext, pPresentData->Flags.Value);
      if (SUCCEEDED(hr) || hr == DXGI_ERROR_DEVICE_HUNG)
         return hr;
      D3D10UmdErrorPrintf("_Present: runtime present %08lx, falling back to GDI\n", (unsigned long)hr);
      static bool logged;
      if (!logged) {
         logged = true;
         DebugPrintf("_Present: runtime present failed %08lx, GDI fallback from now on\n", hr);
      }
   }
#endif
   if (!screen->flush_frontbuffer) {
      HRESULT hr = PresentByGdi(device, pSrcResource ? pSrcResource->resource : NULL,
                                pPresentData->pDXGIContext);
      device->pipe->flush(device->pipe, NULL, 0);
      return hr;
   }

   device->pipe->flush(device->pipe, NULL, 0);
   screen->flush_frontbuffer(screen, device->pipe,
      pSrcResource->resource, 0, 0, pPresentData->pDXGIContext, 0, NULL);

   return S_OK;
}


/*
 * ----------------------------------------------------------------------
 *
 * _GetGammaCaps --
 *
 *    Return gamma capabilities.
 *
 * ----------------------------------------------------------------------
 */

HRESULT APIENTRY
_GetGammaCaps( DXGI_DDI_ARG_GET_GAMMA_CONTROL_CAPS *GetCaps )
{
   LOG_ENTRYPOINT();

   DXGI_GAMMA_CONTROL_CAPABILITIES *pCaps;

   pCaps = GetCaps->pGammaCapabilities;

   pCaps->ScaleAndOffsetSupported = false;
   pCaps->MinConvertedValue = 0.0;
   pCaps->MaxConvertedValue = 1.0;
   pCaps->NumGammaControlPoints = 17;

   for (UINT i = 0; i < pCaps->NumGammaControlPoints; i++) {
      pCaps->ControlPointPositions[i] = (float)i / (float)(pCaps->NumGammaControlPoints - 1);
   }

   return S_OK;
}


/*
 * ----------------------------------------------------------------------
 *
 * _SetDisplayMode --
 *
 *    Set the resource that is used to scan out to the display.
 *
 * ----------------------------------------------------------------------
 */

HRESULT APIENTRY
_SetDisplayMode( DXGI_DDI_ARG_SETDISPLAYMODE *SetDisplayMode )
{
#ifdef D3D10UMD_HW_SCREEN
   /* Scan out a primary: its runtime-owned allocation goes to pfnSetDisplayModeCb, as the CPU UMD
    * does (WddmSurface.cpp made it at CreateResource). (c) 2026 the ps4-uefi authors, MIT. */
   LOG_ENTRYPOINT();
   Device *device = CastDevice(SetDisplayMode->hDevice);
   Resource *res = CastResource(SetDisplayMode->hResource);
   if (res && WddmSurfacesEnabled(device) && device->KTCallbacks.pfnSetDisplayModeCb) {
      if (!res->wddmAllocation && res->resource) {
         HRESULT hr = WddmCreateSurface(device, res, res->resource, true, false, 0);
         if (FAILED(hr))
            return hr;
      }
      D3DDDICB_SETDISPLAYMODE mode = {};
      mode.hPrimaryAllocation = res->wddmAllocation;
      HRESULT hr = device->KTCallbacks.pfnSetDisplayModeCb(device->hDevice, &mode);
      DebugPrintf("_SetDisplayMode: alloc %x: %08lx\n", res->wddmAllocation, hr);
      if (FAILED(hr))
         D3D10UmdErrorPrintf("_SetDisplayMode: pfnSetDisplayModeCb %08lx (alloc %x)\n", (unsigned long)hr,
                             res->wddmAllocation);
      return hr;
   }
#endif
   LOG_UNSUPPORTED_ENTRYPOINT();

   return S_OK;
}


/*
 * ----------------------------------------------------------------------
 *
 * _SetResourcePriority --
 *
 * ----------------------------------------------------------------------
 */

HRESULT APIENTRY
_SetResourcePriority( DXGI_DDI_ARG_SETRESOURCEPRIORITY *SetResourcePriority )
{
   LOG_ENTRYPOINT();

   /* ignore */

   return S_OK;
}


/*
 * ----------------------------------------------------------------------
 *
 * _QueryResourceResidency --
 *
 * ----------------------------------------------------------------------
 */

HRESULT APIENTRY
_QueryResourceResidency( DXGI_DDI_ARG_QUERYRESOURCERESIDENCY *QueryResourceResidency )
{
   LOG_ENTRYPOINT();

   for (UINT i = 0; i < QueryResourceResidency->Resources; ++i) {
      QueryResourceResidency->pStatus[i] = DXGI_DDI_RESIDENCY_FULLY_RESIDENT;
   }

   return S_OK;
}


/*
 * ----------------------------------------------------------------------
 *
 * _RotateResourceIdentities --
 *
 *    Rotate a list of resources by recreating their views with
 *    the updated rotations.
 *
 * ----------------------------------------------------------------------
 */

#ifdef D3D10UMD_HW_SCREEN
/*
 * Hardware screens rotate identities, not pixels: each resource takes the storage (pipe resource
 * and runtime allocation) of the next one, and every view, the bound framebuffer and the bound
 * sampler views follow. Copying pixels (the software path below) rewrote the surface that had
 * just been presented, while dxgkrnl, which rotates its own allocation handles the same way,
 * expected that allocation untouched: DWM on radeonsi showed a black screen (PS4).
 * (c) 2026 the ps4-uefi authors, MIT. Same contract as the CPU UMD's rotation (MSDN
 * DXGI_DDI_BASE_FUNCTIONS: "rotate the identities ... the driver handles stay in place").
 */
static HRESULT
RotateIdentitiesHw(DXGI_DDI_ARG_ROTATE_RESOURCE_IDENTITIES *args)
{
   Device *device = CastDevice(args->hDevice);
   struct pipe_context *pipe = device->pipe;
   const UINT n = args->Resources;
   Resource *before = (Resource *)calloc(n, sizeof(Resource));
   if (!before)
      return E_OUTOFMEMORY;
   for (UINT i = 0; i < n; ++i) {
      Resource *r = CastResource(args->pResources[i]);
      if (!r || !r->resource || r->resource->target != PIPE_TEXTURE_2D || r->resource->last_level) {
         free(before);
         return E_NOTIMPL;
      }
      before[i] = *r;
   }
   auto rotated = [&](struct pipe_resource *res) -> struct pipe_resource * {
      for (UINT i = 0; i < n; ++i)
         if (res == before[i].resource)
            return before[(i + 1) % n].resource;
      return res;
   };

   /* New sampler views first, so that a failure leaves everything as it was. */
   struct Change { ShaderResourceView *view; struct pipe_sampler_view *next; };
   UINT nchanges = 0, cap = 0;
   for (ShaderResourceView *v = device->shaderResourceViews; v; v = v->next)
      cap++;
   Change *changes = (Change *)calloc(cap ? cap : 1, sizeof(Change));
   if (!changes) {
      free(before);
      return E_OUTOFMEMORY;
   }
   for (ShaderResourceView *v = device->shaderResourceViews; v; v = v->next) {
      if (!v->handle || rotated(v->handle->texture) == v->handle->texture)
         continue;
      struct pipe_sampler_view *next = pipe->create_sampler_view(pipe, rotated(v->handle->texture), v->handle);
      if (!next) {
         for (UINT i = 0; i < nchanges; ++i)
            pipe->sampler_view_release(pipe, changes[i].next);
         free(changes);
         free(before);
         return E_OUTOFMEMORY;
      }
      changes[nchanges].view = v;
      changes[nchanges++].next = next;
   }

   for (UINT i = 0; i < n; ++i) {
      Resource *r = CastResource(args->pResources[i]);
      const Resource &nx = before[(i + 1) % n];
      /* Storage moves; the runtime handle (hRTResource) and the per-handle CPU state stay. */
      r->resource = nx.resource;
      r->wddmAllocation = nx.wddmAllocation;
      r->wddmVa = nx.wddmVa;
      r->wddmBytes = nx.wddmBytes;
      r->wddmPitch = nx.wddmPitch;
      r->wddmOwned = nx.wddmOwned;
      r->wddmSurface = nx.wddmSurface;
   }
   for (RenderTargetView *v = device->renderTargetViews; v; v = v->next)
      pipe_resource_reference(&v->surface.texture, rotated(v->surface.texture));
   for (UINT i = 0; i < device->fb.nr_cbufs; ++i)
      pipe_resource_reference(&device->fb.cbufs[i].texture, rotated(device->fb.cbufs[i].texture));
   pipe->set_framebuffer_state(pipe, &device->fb);

   for (UINT c = 0; c < nchanges; ++c) {
      struct pipe_sampler_view *old = changes[c].view->handle;
      for (UINT sh = 0; sh < MESA_SHADER_STAGES; ++sh)
         for (UINT i = 0; i < PIPE_MAX_SHADER_SAMPLER_VIEWS; ++i)
            if (device->sampler_views[sh][i] == old)
               device->sampler_views[sh][i] = changes[c].next;
      changes[c].view->handle = changes[c].next;
      pipe->sampler_view_release(pipe, old);
   }
   if (nchanges)
      for (mesa_shader_stage sh = MESA_SHADER_VERTEX; sh <= MESA_SHADER_FRAGMENT; sh = (mesa_shader_stage)(sh + 1))
         if (sh == MESA_SHADER_VERTEX || sh == MESA_SHADER_GEOMETRY || sh == MESA_SHADER_FRAGMENT)
            pipe->set_sampler_views(pipe, sh, 0, DeviceSamplerViewSlots(pipe, sh), 0, device->sampler_views[sh]);
   free(changes);
   free(before);
   return S_OK;
}
#endif

HRESULT APIENTRY
_RotateResourceIdentities( DXGI_DDI_ARG_ROTATE_RESOURCE_IDENTITIES *RotateResourceIdentities )
{
   LOG_ENTRYPOINT();

   if (RotateResourceIdentities->Resources <= 1) {
      return S_OK;
   }

#ifdef D3D10UMD_HW_SCREEN
   if (!CastPipeDevice(RotateResourceIdentities->hDevice)->screen->flush_frontbuffer) {
      HRESULT hr = RotateIdentitiesHw(RotateResourceIdentities);
      if (FAILED(hr))
         D3D10UmdErrorPrintf("_RotateResourceIdentities: %08lx (%u resources)\n", (unsigned long)hr,
                             RotateResourceIdentities->Resources);
      return hr;
   }
#endif

   struct pipe_context *pipe = CastPipeDevice(RotateResourceIdentities->hDevice);
   struct pipe_screen *screen = pipe->screen;

   struct pipe_resource *resource0 = CastPipeResource(RotateResourceIdentities->pResources[0]);

   assert(resource0);
   LOG_UNSUPPORTED(resource0->last_level);

   /*
    * XXX: Copying is not very efficient, but it is much simpler than the
    * alternative of recreating all views.
    */

   struct pipe_resource *temp_resource;
   temp_resource = screen->resource_create(screen, resource0);
   assert(temp_resource);
   if (!temp_resource) {
      return E_OUTOFMEMORY;
   }

   struct pipe_box src_box;
   src_box.x = 0;
   src_box.y = 0;
   src_box.z = 0;
   src_box.width  = resource0->width0;
   src_box.height = resource0->height0;
   src_box.depth  = resource0->depth0;

   for (UINT i = 0; i < RotateResourceIdentities->Resources + 1; ++i) {
      struct pipe_resource *src_resource;
      struct pipe_resource *dst_resource;

      if (i < RotateResourceIdentities->Resources) {
         src_resource = CastPipeResource(RotateResourceIdentities->pResources[i]);
      } else {
         src_resource = temp_resource;
      }

      if (i > 0) {
         dst_resource = CastPipeResource(RotateResourceIdentities->pResources[i - 1]);
      } else {
         dst_resource = temp_resource;
      }

      assert(dst_resource);
      assert(src_resource);

      pipe->resource_copy_region(pipe,
                                 dst_resource,
                                 0, // dst_level
                                 0, 0, 0, // dst_x,y,z
                                 src_resource,
                                 0, // src_level
                                 &src_box);
   }

   pipe_resource_reference(&temp_resource, NULL);

   return S_OK;
}


/*
 * ----------------------------------------------------------------------
 *
 * _Blt --
 *
 *    Do a blt between two subresources. Apply MSAA resolve, format
 *    conversion and stretching.
 *
 * ----------------------------------------------------------------------
 */

HRESULT APIENTRY
_Blt(DXGI_DDI_ARG_BLT *Blt)
{
   LOG_ENTRYPOINT();

   /* A plain (optionally stretching/converting) copy between two 2D resources through pipe->blit;
    * rotation and resolve are not handled. (c) 2026 the ps4-uefi authors, MIT. */
   struct pipe_context *pipe = CastPipeDevice(Blt->hDevice);
   struct pipe_resource *dst = CastPipeResource(Blt->hDstResource);
   struct pipe_resource *src = CastPipeResource(Blt->hSrcResource);
   if (!pipe || !dst || !src || Blt->DstRight <= Blt->DstLeft || Blt->DstBottom <= Blt->DstTop) {
      LOG_UNSUPPORTED(true);
      return S_OK;
   }
   LOG_UNSUPPORTED(Blt->Rotate != DXGI_DDI_MODE_ROTATION_IDENTITY && Blt->Rotate != DXGI_DDI_MODE_ROTATION_UNSPECIFIED);

   struct pipe_blit_info info;
   memset(&info, 0, sizeof info);
   info.dst.resource = dst;
   info.dst.level = Blt->DstSubresource % (dst->last_level + 1);
   info.dst.format = dst->format;
   u_box_2d(Blt->DstLeft, Blt->DstTop, Blt->DstRight - Blt->DstLeft, Blt->DstBottom - Blt->DstTop, &info.dst.box);
   info.src.resource = src;
   info.src.level = Blt->SrcSubresource % (src->last_level + 1);
   info.src.format = src->format;
   u_box_2d(0, 0, u_minify(src->width0, info.src.level), u_minify(src->height0, info.src.level), &info.src.box);
   info.mask = PIPE_MASK_RGBA;
   info.filter = PIPE_TEX_FILTER_LINEAR;
   pipe->blit(pipe, &info);
   return S_OK;
}
