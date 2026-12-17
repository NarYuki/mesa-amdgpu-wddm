/**************************************************************************
 *
 * Copyright 2009-2010 VMware, Inc.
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
 *
 **************************************************************************/

/**
 * @file
 * Softpipe/LLVMpipe support.
 *
 * @author Jose Fonseca <jfonseca@vmware.com>
 */


#include <windows.h>

#include "util/u_debug.h"
#include "stw_winsys.h"
#include "stw_device.h"
#include "gdi/gdi_sw_winsys.h"
#include "pipe/p_screen.h"
#include "pipe/p_context.h"

#ifdef GALLIUM_SOFTPIPE
#include "softpipe/sp_texture.h"
#include "softpipe/sp_screen.h"
#include "softpipe/sp_public.h"
#endif

#ifdef GALLIUM_LLVMPIPE
#include "llvmpipe/lp_texture.h"
#include "llvmpipe/lp_screen.h"
#include "llvmpipe/lp_public.h"
#endif

#ifdef GALLIUM_D3D12
#include "d3d12/wgl/d3d12_wgl_public.h"
#endif

#ifdef GALLIUM_ZINK
#include "zink/zink_public.h"
#endif

#ifdef GALLIUM_RADEONSI_WDDM
/*
 * radeonsi on the WDDM winsys (the PS4's Liverpool): the OpenGL driver of that adapter. MIT, the ps4-uefi authors.
 * The screen is the one d3d10umd makes, without a D3D runtime (the winsys finds the adapter itself). A frame is
 * presented as the Vulkan driver's WSI presents its own: blitted into a linear texture, which the D3D driver DLL
 * next to this one takes by its GPU virtual address and shows on the window through a composition swap chain
 * (frontends/d3d10umd/WindowBridge.h) - no copy through the CPU.
 */
#include "amdgpu/wddm/amdgpu_wddm_public.h"
#include "util/u_inlines.h"
#include "util/simple_mtx.h"
#include "util/format/u_format.h"

static bool use_radeonsi_wddm = false;

typedef long (*wgl_bridge_fn)(void *window, unsigned long long va, unsigned width, unsigned height,
                              unsigned pitch_bytes, unsigned format, unsigned sync_interval);

#ifdef _WIN64
#define PS4_UMD_DLL "bc250d3d_radeonsi.dll"
#else
#define PS4_UMD_DLL "bc250d3d_radeonsi32.dll"
#endif

static wgl_bridge_fn
radeonsi_wddm_bridge(void)
{
   static wgl_bridge_fn fn;
   static bool tried;

   if (tried)
      return fn;
   tried = true;
   HMODULE umd = GetModuleHandleA(PS4_UMD_DLL);
   if (!umd) {
      char path[MAX_PATH + 32];
      HMODULE self = NULL;
      if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                             (LPCSTR)(void *)&radeonsi_wddm_bridge, &self) &&
          GetModuleFileNameA(self, path, MAX_PATH)) {
         char *slash = strrchr(path, '\\');
         if (slash) {
            strcpy(slash + 1, PS4_UMD_DLL);
            umd = LoadLibraryExA(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
         }
      }
   }
   if (umd)
      fn = (wgl_bridge_fn)(void *)GetProcAddress(umd, "WindowBridgePresentLinear");
   if (!fn)
      fprintf(stderr, "wgl: no WindowBridgePresentLinear in " PS4_UMD_DLL " (error %lu): nothing is presented\n",
              GetLastError());
   return fn;
}

/* Frames reach the window on a thread of their own.
 *
 * The D3D driver's bridge reads the frame on its own context, so the copy into the stage texture must have ended
 * before the bridge is called, and the bridge's own Present waits for its blit as well. Done on the application's
 * thread (as this was until 2026-12-05) that made every SwapBuffers a glFinish plus a synchronous Present: the
 * processor could not start the next frame while the GPU drew this one, so a frame cost the sum of the two instead
 * of the larger. Minecraft ran at about 30 frames a second with the GPU 42 % busy and no core full.
 *
 * Now SwapBuffers copies the frame into one of two stage textures, submits, and hands texture and fence to the
 * presenter thread, which waits for the fence and calls the bridge. Two frames may be on their way; a third waits
 * for the oldest (the semaphore), so the application is never more than two frames ahead of the screen. A stage
 * texture is reused only after its frame was presented, and a size change waits for both to be idle first: the
 * bridge reads a stage by its GPU address, which must not go away under it. */
#define WDDM_STAGES 2
struct wddm_frame {
   struct pipe_resource *stage;
   struct pipe_fence_handle *fence;
   HWND window;
   uint64_t va;
   unsigned pitch;
};
static struct {
   struct pipe_screen *screen;
   wgl_bridge_fn bridge;
   struct pipe_resource *stage[WDDM_STAGES];
   struct wddm_frame queue[WDDM_STAGES];
   unsigned produced, consumed;
   HANDLE idle, work, thread;      /* idle: stage textures free to fill; work: frames queued */
} wddm_presenter;

static DWORD WINAPI
radeonsi_wddm_presenter(void *unused)
{
   (void)unused;
   /* The frame is done when this thread has handed it on: above the application's workers. */
   SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
   for (;;) {
      struct wddm_frame *f;

      WaitForSingleObject(wddm_presenter.work, INFINITE);
      f = &wddm_presenter.queue[wddm_presenter.consumed % WDDM_STAGES];
      if (f->fence) {
         wddm_presenter.screen->fence_finish(wddm_presenter.screen, NULL, f->fence, 2000ull * 1000 * 1000);
         wddm_presenter.screen->fence_reference(wddm_presenter.screen, &f->fence, NULL);
      }
      wddm_presenter.bridge(f->window, f->va, f->stage->width0, f->stage->height0, f->pitch, 0, 0);
      wddm_presenter.consumed++;
      ReleaseSemaphore(wddm_presenter.idle, 1, NULL);
   }
   return 0;
}

static void
radeonsi_wddm_present(struct pipe_screen *screen, struct pipe_context *ctx, struct pipe_resource *res, HDC hDC)
{
   static simple_mtx_t lock = SIMPLE_MTX_INITIALIZER;
   static struct pipe_context *own;
   HWND window = WindowFromDC(hDC);
   wgl_bridge_fn bridge = radeonsi_wddm_bridge();
   struct pipe_fence_handle *fence = NULL;
   struct pipe_resource *stage;
   struct pipe_blit_info blit;
   struct wddm_frame *frame;
   uint64_t va;
   unsigned pitch, slot;

   if (!window || !bridge || !res)
      return;
   simple_mtx_lock(&lock);
   if (!wddm_presenter.thread) {
      wddm_presenter.screen = screen;
      wddm_presenter.bridge = bridge;
      wddm_presenter.idle = CreateSemaphoreA(NULL, WDDM_STAGES, WDDM_STAGES, NULL);
      wddm_presenter.work = CreateSemaphoreA(NULL, 0, WDDM_STAGES, NULL);
      wddm_presenter.thread = CreateThread(NULL, 0, radeonsi_wddm_presenter, NULL, 0, NULL);
   }
   if (!wddm_presenter.thread || !wddm_presenter.idle || !wddm_presenter.work) {
      simple_mtx_unlock(&lock);
      return;
   }
   if (!ctx) {
      if (!own)
         own = screen->context_create(screen, NULL, 0);
      ctx = own;
   }
   /* A stage texture to fill: at most WDDM_STAGES frames are outstanding. */
   WaitForSingleObject(wddm_presenter.idle, INFINITE);
   slot = wddm_presenter.produced % WDDM_STAGES;
   stage = wddm_presenter.stage[slot];
   if (stage && (stage->width0 != res->width0 || stage->height0 != res->height0)) {
      /* The size changed: every outstanding frame first (the other tokens), then the textures go. */
      for (unsigned i = 1; i < WDDM_STAGES; i++)
         WaitForSingleObject(wddm_presenter.idle, INFINITE);
      for (unsigned i = 0; i < WDDM_STAGES; i++)
         pipe_resource_reference(&wddm_presenter.stage[i], NULL);
      ReleaseSemaphore(wddm_presenter.idle, WDDM_STAGES - 1, NULL);
      stage = NULL;
   }
   if (!stage) {
      struct pipe_resource templ;

      memset(&templ, 0, sizeof templ);
      templ.target = PIPE_TEXTURE_2D;
      templ.format = PIPE_FORMAT_B8G8R8A8_UNORM;
      templ.width0 = res->width0;
      templ.height0 = res->height0;
      templ.depth0 = 1;
      templ.array_size = 1;
      templ.bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_LINEAR;
      stage = wddm_presenter.stage[slot] = screen->resource_create(screen, &templ);
   }
   if (ctx && stage && radeonsi_wddm_resource_linear(stage, &va, &pitch)) {
      memset(&blit, 0, sizeof blit);
      blit.src.resource = res;
      blit.src.format = res->format;
      u_box_2d(0, 0, res->width0, res->height0, &blit.src.box);
      blit.dst.resource = stage;
      blit.dst.format = stage->format;
      u_box_2d(0, 0, res->width0, res->height0, &blit.dst.box);
      blit.mask = PIPE_MASK_RGBA;
      blit.filter = PIPE_TEX_FILTER_NEAREST;
      ctx->blit(ctx, &blit);
      /* The D3D driver reads the texture on its own context: the copy must have ended, which the presenter
       * thread waits for. The swap interval is the frontend's (stw_framebuffer.c waits itself). */
      ctx->flush(ctx, &fence, 0);
      frame = &wddm_presenter.queue[slot];
      frame->stage = stage;
      frame->fence = fence;
      frame->window = window;
      frame->va = va;
      frame->pitch = pitch;
      wddm_presenter.produced++;
      ReleaseSemaphore(wddm_presenter.work, 1, NULL);
   } else {
      ReleaseSemaphore(wddm_presenter.idle, 1, NULL);
   }
   simple_mtx_unlock(&lock);
}
#endif

#ifdef GALLIUM_LLVMPIPE
static bool use_llvmpipe = false;
#endif
#ifdef GALLIUM_D3D12
static bool use_d3d12 = false;
#endif
#ifdef GALLIUM_ZINK
static bool use_zink = false;
#endif

static const char *created_driver_name = NULL;

static struct pipe_screen *
wgl_screen_create_by_name(HDC hDC, const char* driver, struct sw_winsys *winsys)
{
   struct pipe_screen* screen = NULL;

#ifdef GALLIUM_LLVMPIPE
   if (strcmp(driver, "llvmpipe") == 0) {
      screen = llvmpipe_create_screen(winsys);
      if (screen)
         use_llvmpipe = true;
   }
#endif
#ifdef GALLIUM_D3D12
   if (strcmp(driver, "d3d12") == 0) {
      screen = d3d12_wgl_create_screen(winsys, hDC);
      if (screen)
         use_d3d12 = true;
   }
#endif
#ifdef GALLIUM_ZINK
   if (strcmp(driver, "zink") == 0) {
      screen = zink_create_screen(winsys, NULL);
      if (screen)
         use_zink = true;
   }
#endif
#ifdef GALLIUM_SOFTPIPE
   if (strcmp(driver, "softpipe") == 0) {
      screen = softpipe_create_screen(winsys);
   }
#endif

   return screen;
}

static struct pipe_screen *
wgl_screen_create(HDC hDC)
{
   struct sw_winsys *winsys;
   UNUSED bool sw_only = debug_get_bool_option("LIBGL_ALWAYS_SOFTWARE", false);

#ifdef GALLIUM_RADEONSI_WDDM
   {
      struct amdgpu_wddm_adapter adapter = {0};       /* LUID 0: the first adapter of this driver */
      struct pipe_screen_config config = {0};
      struct pipe_screen *screen = radeonsi_screen_create_wddm(&adapter, &config);

      if (screen) {
         use_radeonsi_wddm = true;
         created_driver_name = "radeonsi";
         return screen;
      }
   }
#endif

   winsys = gdi_create_sw_winsys(gdi_sw_acquire_hdc_by_value, gdi_sw_release_hdc_by_value);
   if (!winsys)
      return NULL;

   const char *const drivers[] = {
      debug_get_option("GALLIUM_DRIVER", ""),
#ifdef GALLIUM_D3D12
      sw_only ? "" : "d3d12",
#endif
#ifdef GALLIUM_ZINK
      sw_only ? "" : "zink",
#endif
#if defined(GALLIUM_LLVMPIPE)
      "llvmpipe",
#endif
#if defined(GALLIUM_SOFTPIPE)
      "softpipe",
#endif
   };

   /* If the default driver screen creation fails, fall back to the next option in the
    * sorted list. Don't do this if GALLIUM_DRIVER is specified.
    */
   for (unsigned i = 0; i < ARRAY_SIZE(drivers); ++i) {
      struct pipe_screen* screen = wgl_screen_create_by_name(hDC, drivers[i], winsys);
      if (screen) {
         created_driver_name = drivers[i];
         return screen;
      }
      if (i == 0 && drivers[i][0] != '\0')
         break;
   }

   winsys->destroy(winsys);
   return NULL;
}


static void
wgl_present(struct pipe_screen *screen,
            struct pipe_context *ctx,
            struct pipe_resource *res,
            HDC hDC)
{
   /* This will fail if any interposing layer (trace, debug, etc) has
    * been introduced between the gallium frontends and the pipe driver.
    *
    * Ideally this would get replaced with a call to
    * pipe_screen::flush_frontbuffer().
    *
    * Failing that, it may be necessary for intervening layers to wrap
    * other structs such as this stw_winsys as well...
    */

#if defined(HAVE_SWRAST)
   struct sw_winsys *winsys = NULL;
   struct sw_displaytarget *dt = NULL;
#endif

#ifdef GALLIUM_RADEONSI_WDDM
   if (use_radeonsi_wddm) {
      radeonsi_wddm_present(screen, ctx, res, hDC);
      return;
   }
#endif

#ifdef GALLIUM_LLVMPIPE
   if (use_llvmpipe) {
      winsys = llvmpipe_screen(screen)->winsys;
      dt = llvmpipe_resource(res)->dt;
      gdi_sw_display(winsys, dt, hDC);
      return;
   }
#endif

#ifdef GALLIUM_D3D12
   if (use_d3d12) {
      d3d12_wgl_present(screen, ctx, res, hDC);
      return;
   }
#endif

#ifdef GALLIUM_ZINK
   if (use_zink) {
      screen->flush_frontbuffer(screen, ctx, res, 0, 0, hDC, 0, NULL);
      return;
   }
#endif

#ifdef GALLIUM_SOFTPIPE
   winsys = softpipe_screen(screen)->winsys,
   dt = softpipe_resource(res)->dt,
   gdi_sw_display(winsys, dt, hDC);
#endif
}


#if WINVER >= 0xA00
static bool
wgl_get_adapter_luid(struct pipe_screen* screen,
   HDC hDC,
   LUID* adapter_luid)
{
   if (!stw_dev || !stw_dev->callbacks.pfnGetAdapterLuid)
      return false;

   stw_dev->callbacks.pfnGetAdapterLuid(hDC, adapter_luid);
   return true;
}
#endif


static struct stw_winsys_framebuffer *
wgl_create_framebuffer(struct pipe_screen *screen,
                       HWND hWnd,
                       int iPixelFormat)
{
#ifdef GALLIUM_D3D12
   if (use_d3d12)
      return d3d12_wgl_create_framebuffer(screen, hWnd, iPixelFormat);
#endif
   return NULL;
}

static const char *
wgl_get_name(void)
{
   return created_driver_name;
}


static bool
wgl_present_needs_finish(void)
{
#ifdef GALLIUM_RADEONSI_WDDM
   /* The presenter thread waits for the frame's fence before it presents. */
   if (use_radeonsi_wddm)
      return false;
#endif
   return true;
}

static const struct stw_winsys stw_winsys = {
   &wgl_screen_create,
   &wgl_present,
#if WINVER >= 0xA00
   &wgl_get_adapter_luid,
#else
   NULL, /* get_adapter_luid */
#endif
   NULL, /* shared_surface_open */
   NULL, /* shared_surface_close */
   NULL, /* compose */
   &wgl_create_framebuffer,
   &wgl_get_name,
   &wgl_present_needs_finish,
};


EXTERN_C BOOL WINAPI
DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved);


BOOL WINAPI
DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved)
{
   switch (fdwReason) {
   case DLL_PROCESS_ATTACH:
      stw_init(&stw_winsys);
      stw_init_thread();
      break;

   case DLL_THREAD_ATTACH:
      stw_init_thread();
      break;

   case DLL_THREAD_DETACH:
      stw_cleanup_thread();
      break;

   case DLL_PROCESS_DETACH:
      if (lpvReserved == NULL) {
         // We're being unloaded from the process.
         stw_cleanup_thread();
         stw_cleanup();
      } else {
         // Process itself is terminating, and all threads and modules are
         // being detached.
         //
         // The order threads (including llvmpipe rasterizer threads) are
         // destroyed can not be relied up, so it's not safe to cleanup.
         //
         // However global destructors (e.g., LLVM's) will still be called, and
         // if Microsoft OPENGL32.DLL's DllMain is called after us, it will
         // still try to invoke DrvDeleteContext to destroys all outstanding,
         // so set stw_dev to NULL to return immediately if that happens.
         stw_dev = NULL;
      }
      break;
   }
   return true;
}
