/*
 * Copyright © 2026 the ps4-uefi authors
 * SPDX-License-Identifier: MIT
 *
 * The whole D3D path on the AMD adapter: DXGI picks the adapter with vendor 0x1002,
 * D3D11CreateDevice loads whatever UMD that adapter's driver registers (bc250d3d_radeonsi.dll
 * when the router/INF points at it), then ClearRenderTargetView on a 64x64 RGBA8 target,
 * CopyResource to a staging texture, Map, CPU check. A watchdog thread ends the process after
 * 60 s, so a hang prints FAIL instead of freezing.
 * Usage: rsid3d11.exe   (verdict also in rsid3d11.txt; exit code 0 on PASS)
 * Diagnostics: every step is logged before it runs; fatal exceptions are logged with a
 * module+RVA stack; D3D10UMD_TRACE=<file> makes the UMD log every DDI call to <file>.
 */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d11.h>
#include <psapi.h>
#include <dxgi1_2.h>
#include <stdarg.h>
#include <stdio.h>

static FILE *vlog;
static void
out(const char *fmt, ...)
{
   va_list ap;
   va_start(ap, fmt);
   vprintf(fmt, ap);
   va_end(ap);
   if (vlog) {
      va_start(ap, fmt);
      vfprintf(vlog, fmt, ap);
      va_end(ap);
      fflush(vlog);
   }
   fflush(stdout);
}

static volatile const char *g_step = "start";

/* Each step goes to the file before it runs: after a crash, the last "step:" line is the one. */
#define STEP(name) (g_step = (name), out("step: %s\n", (name)))

static void
describe(const void *addr, char *buf, size_t n)
{
   HMODULE m = NULL;
   wchar_t path[MAX_PATH];
   if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          (LPCWSTR)addr, &m) && GetModuleFileNameW(m, path, MAX_PATH)) {
      const wchar_t *b = wcsrchr(path, L'\\');
      snprintf(buf, n, "%ls+0x%llx", b ? b + 1 : path, (unsigned long long)((const char *)addr - (const char *)m));
   } else {
      snprintf(buf, n, "%p", addr);
   }
}

/* Fatal exceptions (heap corruption 0xC0000374, access violation, stack overflow, fail-fast):
 * code, faulting module+RVA and the stack as module+RVA, written before the process dies.
 * With page heap on (gflags /p /enable rsid3d11.exe /full) an overflow faults at the write. */
static LONG CALLBACK
on_exception(PEXCEPTION_POINTERS ep)
{
   DWORD code = ep->ExceptionRecord->ExceptionCode;
   if (code < 0xC0000000u || code == 0xE06D7363u /* C++ throw */)
      return EXCEPTION_CONTINUE_SEARCH;
   static volatile LONG once;
   if (InterlockedExchange(&once, 1))
      return EXCEPTION_CONTINUE_SEARCH;
   char where[300];
   describe(ep->ExceptionRecord->ExceptionAddress, where, sizeof where);
   out("EXCEPTION 0x%08lx at %s, step %s, thread %lu\n", code, where, (const char *)g_step, GetCurrentThreadId());
   if (code == 0xC0000005u && ep->ExceptionRecord->NumberParameters >= 2)
      out("  %s address 0x%llx\n", ep->ExceptionRecord->ExceptionInformation[0] ? "write" : "read",
          (unsigned long long)ep->ExceptionRecord->ExceptionInformation[1]);
   void *frames[48];
   USHORT nf = RtlCaptureStackBackTrace(0, 48, frames, NULL);
   for (USHORT i = 0; i < nf; i++) {
      describe(frames[i], where, sizeof where);
      out("  #%u %s\n", i, where);
   }
   out("rsid3d11: FAIL (exception)\n");
   return EXCEPTION_CONTINUE_SEARCH;
}
static DWORD WINAPI
watchdog(void *arg)
{
   Sleep(60 * 1000);
   out("FAIL watchdog: no progress in 60 s (step: %s)\nrsid3d11: FAIL\n", (const char *)g_step);
   ExitProcess(3);
   return 0;
}

#define TRY(what, hr_expr)                                                                       \
   do {                                                                                          \
      STEP(what);                                                                                \
      HRESULT hr_ = (hr_expr);                                                                   \
      if (FAILED(hr_)) {                                                                         \
         out("FAIL %s: 0x%08lx\nrsid3d11: FAIL\n", what, (unsigned long)hr_);                  \
         return 1;                                                                               \
      }                                                                                          \
   } while (0)

int
main(void)
{
   IDXGIFactory1 *factory = NULL;
   IDXGIAdapter1 *adapter = NULL, *it = NULL;
   DXGI_ADAPTER_DESC1 desc;
   ID3D11Device *dev = NULL;
   ID3D11DeviceContext *imm = NULL;
   ID3D11Texture2D *rt = NULL, *staging = NULL;
   ID3D11RenderTargetView *rtv = NULL;
   D3D_FEATURE_LEVEL got;
   const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};

   vlog = fopen("rsid3d11.txt", "w");
   AddVectoredExceptionHandler(1, on_exception);
   CreateThread(NULL, 0, watchdog, NULL, 0, NULL);

   TRY("CreateDXGIFactory1", CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&factory));
   for (UINT i = 0; IDXGIFactory1_EnumAdapters1(factory, i, &it) == S_OK; i++) {
      IDXGIAdapter1_GetDesc1(it, &desc);
      out("adapter %u: %ls vendor %04x device %04x\n", i, desc.Description, desc.VendorId, desc.DeviceId);
      if (!adapter && desc.VendorId == 0x1002)
         adapter = it;
      else
         IDXGIAdapter1_Release(it);
   }
   if (!adapter) {
      out("FAIL no adapter with vendor 0x1002\nrsid3d11: FAIL\n");
      return 1;
   }

   TRY("D3D11CreateDevice", D3D11CreateDevice((IDXGIAdapter *)adapter, D3D_DRIVER_TYPE_UNKNOWN, NULL, 0, levels,
                                              3, D3D11_SDK_VERSION, &dev, &got, &imm));
   out("device: feature level 0x%x\n", (unsigned)got);

   STEP("module check");
   /* Which D3D UMD the runtime (through bc250d3d_router.dll) loaded into this process. */
   {
      HMODULE mods[1024];
      DWORD need = 0;
      int radeonsi = 0;
      if (EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &need)) {
         for (DWORD i = 0; i < need / sizeof(HMODULE) && i < 1024; i++) {
            wchar_t path[MAX_PATH];
            if (!GetModuleFileNameW(mods[i], path, MAX_PATH))
               continue;
            const wchar_t *base = wcsrchr(path, L'\\');
            base = base ? base + 1 : path;
            if (!_wcsnicmp(base, L"bc250d3d", 8) || !_wcsicmp(base, L"ps4gpuumd.dll")) {
               out("umd module: %ls\n", path);
               if (!_wcsicmp(base, L"bc250d3d_radeonsi.dll"))
                  radeonsi = 1;
            }
         }
      }
      if (!radeonsi) {
         out("FAIL bc250d3d_radeonsi.dll is not loaded (router routed this process elsewhere; see C:\\ps4gpu-route)\n"
             "rsid3d11: FAIL\n");
         return 1;
      }
   }

   D3D11_TEXTURE2D_DESC td = {
      .Width = 64, .Height = 64, .MipLevels = 1, .ArraySize = 1,
      .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = {1, 0},
      .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_RENDER_TARGET,
   };
   TRY("CreateTexture2D(rt)", ID3D11Device_CreateTexture2D(dev, &td, NULL, &rt));
   td.Usage = D3D11_USAGE_STAGING;
   td.BindFlags = 0;
   td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
   TRY("CreateTexture2D(staging)", ID3D11Device_CreateTexture2D(dev, &td, NULL, &staging));
   TRY("CreateRenderTargetView", ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)rt, NULL, &rtv));

   const float color[4] = {0.25f, 0.5f, 0.75f, 1.0f}; /* 0x40 0x80 0xbf 0xff */
   STEP("ClearRenderTargetView");
   ID3D11DeviceContext_ClearRenderTargetView(imm, rtv, color);
   STEP("CopyResource");
   ID3D11DeviceContext_CopyResource(imm, (ID3D11Resource *)staging, (ID3D11Resource *)rt);
   D3D11_MAPPED_SUBRESOURCE m;
   TRY("Map(staging)", ID3D11DeviceContext_Map(imm, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &m));
   STEP("check pixels");
   unsigned bad = 0;
   const unsigned char want[4] = {0x40, 0x80, 0xbf, 0xff};
   for (unsigned y = 0; y < 64 && !bad; y++)
      for (unsigned x = 0; x < 64; x++) {
         const unsigned char *p = (const unsigned char *)m.pData + y * m.RowPitch + x * 4;
         for (unsigned c = 0; c < 4; c++)
            if (p[c] < want[c] - 1 || p[c] > want[c] + 1) { /* UNORM rounding */
               out("FAIL pixel (%u,%u) = %02x%02x%02x%02x\n", x, y, p[0], p[1], p[2], p[3]);
               bad = 1;
               break;
            }
         if (bad)
            break;
      }
   STEP("Unmap");
   ID3D11DeviceContext_Unmap(imm, (ID3D11Resource *)staging, 0);

   out("pixels: %s\n", bad ? "FAIL" : "ok");
   STEP("release RTV");
   ID3D11RenderTargetView_Release(rtv);
   STEP("release staging");
   ID3D11Texture2D_Release(staging);
   STEP("release RT");
   ID3D11Texture2D_Release(rt);
   STEP("release context (flush)");
   ID3D11DeviceContext_ClearState(imm);
   ID3D11DeviceContext_Flush(imm);
   ID3D11DeviceContext_Release(imm);
   STEP("release device (DestroyDevice, CloseAdapter)");
   ID3D11Device_Release(dev);
   STEP("release DXGI");
   IDXGIAdapter1_Release(adapter);
   IDXGIFactory1_Release(factory);
   out("teardown: ok\n");
   /* PASS needs both: the pixels and a clean teardown (an exception in it never reaches here). */
   out("rsid3d11: %s\n", bad ? "FAIL" : "PASS");
   return bad;
}
