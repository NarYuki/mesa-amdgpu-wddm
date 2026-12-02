/*
 * Copyright © 2026 the ps4-uefi authors
 * SPDX-License-Identifier: MIT
 *
 * D3D11 draws on the AMD adapter through the router (bc250d3d_radeonsi.dll), toward DWM:
 *   tri      VS+PS triangle into a 64x64 target, readback of inside and outside pixels
 *   quad     a 2x2 texture through a point sampler on a full-target quad, readback per quadrant
 *   frames N N frames (clear + triangle + Present) on a hidden window's swapchain (flip model,
 *            blt model if flip is refused), an offscreen draw check every 500 frames
 *   soak S   the same for S seconds, fps every 10 s, device-removed checked every frame
 *   vb       a triangle from a vertex buffer through an input layout (slot 1, so the buffer count
 *            follows the layout), then the SV_VertexID triangle again (layout removed)
 *   share    DWM-style redirection: a MISC_SHARED texture cleared on this device, opened by a second
 *            device (OpenSharedResource), read back there
 *   dwm N    DWM-style composition across processes: a producer process renders a triangle into a
 *            MISC_SHARED surface and passes its handle; this process opens it, composes it with
 *            a textured quad into a flip-model swapchain for N frames (default 600) and checks the
 *            composed pixels offscreen. Runs in the console session (relayed from session 0).
 *   fullscreen N  DWM's present chain without DWM: an exclusive-fullscreen swapchain (primaries,
 *            SetDisplayMode, Present + RotateResourceIdentities) for N frames (default 300), a
 *            full-screen colour plus a triangle, both cycling every 30 frames. The TV and
 *            the KMD's picture dump (Ps4GpuPictureDump, hwtest.py PICTURE) show whether the
 *            presented primary reached the scan-out: >2 colours = PASS there.
 *   screen   the gate for "does what we present reach the screen": a topmost full-screen window
 *            presents solid magenta through a flip swapchain, then the screen is read back through
 *            the runtime (DXGI desktop duplication of output 0, and GDI GetPixel of the screen
 *            DC). PASS needs magenta from duplication (or from GDI when duplication is not
 *            available). It also bumps the KMD's Ps4GpuPictureNow so the UART shows the scan-out.
 *   dwmlike N  DWM's drawing state: constant buffers (VS transform, PS tint), an index buffer,
 *            a 2-level texture filled with UpdateSubresource, scissor and premultiplied blend,
 *            composed offscreen and then for N frames (default 120) through an exclusive-
 *            fullscreen sequential swap chain (primaries + rotation); both read back.
 *   idx      the triangle with a dynamically indexed local array (indexable temp) in the VS
 * Usage: rsid3d11draw.exe [all | tri | quad | frames N | soak S | idx]
 * Session 0 (SSH): modes that present (all, frames, soak) re-run themselves in the interactive
 * console session through a one-shot scheduled task (schtasks /IT, same user, which must be
 * logged on at the console), wait for the verdict, print the child's log and return its result.   (all = tri quad frames 2000
 * soak 60). Shaders are compiled at run time with the system's d3dcompiler_47.dll.
 * Bounded: a watchdog ends the process with FAIL when no step or frame progresses for 20 s; fatal
 * exceptions are logged with a module+RVA stack. Log and verdict in rsid3d11draw.txt; exit 0 on PASS.
 */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <psapi.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
static volatile ULONGLONG g_progress;
static DWORD g_main_thread;
#define STEP(name) (g_step = (name), g_progress = GetTickCount64(), out("step: %s\n", (name)))
#define PROGRESS() (g_progress = GetTickCount64())

static DWORD WINAPI
watchdog(void *arg)
{
   for (;;) {
      Sleep(1000);
      if (GetTickCount64() - g_progress > 20000) {
         out("FAIL watchdog: no progress in 20 s (step: %s)\nrsid3d11draw: FAIL\n", (const char *)g_step);
         ExitProcess(3);
      }
   }
   return 0;
}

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

static LONG CALLBACK
on_exception(PEXCEPTION_POINTERS ep)
{
   DWORD code = ep->ExceptionRecord->ExceptionCode;
   if (code < 0xC0000000u || code == 0xE06D7363u)
      return EXCEPTION_CONTINUE_SEARCH;
   static volatile LONG once;
   if (InterlockedExchange(&once, 1))
      return EXCEPTION_CONTINUE_SEARCH;
   char where[300];
   describe(ep->ExceptionRecord->ExceptionAddress, where, sizeof where);
   out("EXCEPTION 0x%08lx at %s, step %s, thread %lu%s\n", code, where, (const char *)g_step,
       GetCurrentThreadId(), GetCurrentThreadId() == g_main_thread ? " (main)" : " (not the main thread)");
   if (ep->ExceptionRecord->NumberParameters >= 2)
      out("  access %s 0x%llx\n", ep->ExceptionRecord->ExceptionInformation[0] == 8 ? "execute"
                                  : ep->ExceptionRecord->ExceptionInformation[0] ? "write" : "read",
          (unsigned long long)ep->ExceptionRecord->ExceptionInformation[1]);
   /* A jump into data leaves no unwindable frame: scan the faulting stack for return addresses
    * into loaded modules (the caller chain, with some noise). */
   {
      const ULONG_PTR *sp = (const ULONG_PTR *)ep->ContextRecord->Rsp;
      out("  rsp 0x%p, return-address candidates:\n", (const void *)sp);
      for (unsigned i = 0, shown = 0; i < 512 && shown < 24; i++) {
         HMODULE m = NULL;
         if (IsBadReadPtr(sp + i, sizeof(*sp)))
            break;
         if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                (LPCWSTR)sp[i], &m)) {
            describe((const void *)sp[i], where, sizeof where);
            out("    [rsp+0x%x] %s\n", i * 8, where);
            shown++;
         }
      }
   }
   void *frames[48];
   USHORT nf = RtlCaptureStackBackTrace(0, 48, frames, NULL);
   for (USHORT i = 0; i < nf; i++) {
      describe(frames[i], where, sizeof where);
      out("  #%u %s\n", i, where);
   }
   out("rsid3d11draw: FAIL (exception)\n");
   return EXCEPTION_CONTINUE_SEARCH;
}

#define TRY(what, expr)                                                                          \
   do {                                                                                          \
      STEP(what);                                                                                \
      HRESULT hr_ = (expr);                                                                      \
      if (FAILED(hr_)) {                                                                         \
         out("FAIL %s: 0x%08lx\n", what, (unsigned long)hr_);                                    \
         return 1;                                                                               \
      }                                                                                          \
   } while (0)

/* ---- device ---- */

static ID3D11Device *dev;
static ID3D11DeviceContext *imm;
static IDXGIFactory2 *factory;
static IDXGIAdapter1 *adapter;

static int
create_device(void)
{
   const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
   D3D_FEATURE_LEVEL got;
   IDXGIAdapter1 *it;
   DXGI_ADAPTER_DESC1 desc;

   TRY("CreateDXGIFactory1", CreateDXGIFactory1(&IID_IDXGIFactory2, (void **)&factory));
   for (UINT i = 0; IDXGIFactory2_EnumAdapters1(factory, i, &it) == S_OK; i++) {
      IDXGIAdapter1_GetDesc1(it, &desc);
      if (!adapter && desc.VendorId == 0x1002) {
         adapter = it;
         out("adapter: %ls %04x:%04x\n", desc.Description, desc.VendorId, desc.DeviceId);
      } else {
         IDXGIAdapter1_Release(it);
      }
   }
   if (!adapter) {
      out("FAIL no adapter with vendor 0x1002\n");
      return 1;
   }
   TRY("D3D11CreateDevice", D3D11CreateDevice((IDXGIAdapter *)adapter, D3D_DRIVER_TYPE_UNKNOWN, NULL, 0, levels, 3,
                                              D3D11_SDK_VERSION, &dev, &got, &imm));
   out("feature level 0x%x\n", (unsigned)got);

   HMODULE mods[1024];
   DWORD need = 0;
   int radeonsi = 0;
   if (EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &need))
      for (DWORD i = 0; i < need / sizeof(HMODULE) && i < 1024; i++) {
         wchar_t path[MAX_PATH];
         if (GetModuleFileNameW(mods[i], path, MAX_PATH) && wcsstr(path, L"bc250d3d_radeonsi.dll"))
            radeonsi = 1;
      }
   if (!radeonsi) {
      out("FAIL bc250d3d_radeonsi.dll is not loaded (see C:\\ps4gpu-route)\n");
      return 1;
   }
   return 0;
}

/* ---- shaders ---- */

typedef HRESULT(WINAPI *PFN_D3DCOMPILE)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *, ID3DInclude *,
                                         LPCSTR, LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);

static const char hlsl[] =
   "struct VO { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
   /* No local arrays: a dynamically indexed array becomes an indexable temp (x#[]), a separate
    * translator path, tested on its own by the "idx" mode. */
   "VO vs_tri(uint id : SV_VertexID) {\n"
   "   float x = id == 1 ? 0.8 : (id == 2 ? -0.8 : 0.0); float y = id == 0 ? 0.8 : -0.8;\n"
   "   VO o; o.pos = float4(x, y, 0.0, 1.0); o.uv = float2(0.0, 0.0); return o; }\n"
   "VO vs_quad(uint id : SV_VertexID) {\n"
   "   float x = (id == 2 || id == 4 || id == 5) ? 1.0 : -1.0;\n"
   "   float y = (id == 1 || id == 2 || id == 4) ? 1.0 : -1.0;\n"
   "   VO o; o.pos = float4(x, y, 0.0, 1.0); o.uv = float2(x * 0.5 + 0.5, 0.5 - y * 0.5); return o; }\n"
   "VO vs_tri_idx(uint id : SV_VertexID) {\n"
   "   float2 p[3] = { float2(0.0, 0.8), float2(0.8, -0.8), float2(-0.8, -0.8) };\n"
   "   VO o; o.pos = float4(p[id], 0.0, 1.0); o.uv = float2(0.0, 0.0); return o; }\n"
   "VO vs_vb(float2 p : POSITION) { VO o; o.pos = float4(p, 0.0, 1.0); o.uv = float2(0.0, 0.0); return o; }\n"
   "float4 ps_red(VO i) : SV_Target { return float4(1.0, 0.0, 0.0, 1.0); }\n"
   "Texture2D t : register(t0); SamplerState s : register(s0);\n"
   "float4 ps_tex(VO i) : SV_Target { return t.Sample(s, i.uv); }\n"
   "cbuffer CB : register(b0) { float4 so; float4 tint; };\n"
   "struct VI { float2 p : POSITION; float2 uv : TEXCOORD0; };\n"
   "VO vs_dwm(VI i) { VO o; o.pos = float4(i.p * so.xy + so.zw, 0.0, 1.0); o.uv = i.uv; return o; }\n"
   "float4 ps_dwm(VO i) : SV_Target { return t.Sample(s, i.uv) * tint; }\n"
   "float4 ps_cb(VO i) : SV_Target { return tint; }\n";

static ID3D11VertexShader *vs_tri, *vs_quad, *vs_tri_idx, *vs_vb;
static ID3DBlob *vs_vb_code, *vs_dwm_code;
static ID3D11VertexShader *vs_dwm;
static ID3D11PixelShader *ps_dwm, *ps_cb;
static int want_idx;
static ID3D11PixelShader *ps_red, *ps_tex;

static int
compile(PFN_D3DCOMPILE fn, const char *entry, const char *target, ID3DBlob **code)
{
   ID3DBlob *err = NULL;
   HRESULT hr = fn(hlsl, sizeof(hlsl) - 1, "rsid3d11draw", NULL, NULL, entry, target, 0, 0, code, &err);
   if (FAILED(hr)) {
      out("FAIL D3DCompile %s: 0x%08lx %s\n", entry, (unsigned long)hr,
          err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "");
      return 1;
   }
   return 0;
}

static int
create_shaders(void)
{
   STEP("load d3dcompiler_47.dll");
   HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
   PFN_D3DCOMPILE fn = dc ? (PFN_D3DCOMPILE)(void *)GetProcAddress(dc, "D3DCompile") : NULL;
   if (!fn) {
      out("FAIL no D3DCompile in d3dcompiler_47.dll\n");
      return 1;
   }
   ID3DBlob *b;
#define MAKE(kind, entry, target, out_ptr)                                                        \
   do {                                                                                          \
      STEP("compile " entry);                                                                    \
      if (compile(fn, entry, target, &b))                                                        \
         return 1;                                                                               \
      out("  %s: %u bytes of DXBC\n", entry, (unsigned)ID3D10Blob_GetBufferSize(b));             \
      TRY("Create" #kind " " entry,                                                              \
          ID3D11Device_Create##kind(dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, \
                                    out_ptr));                                                   \
      ID3D10Blob_Release(b);                                                                     \
   } while (0)
   MAKE(VertexShader, "vs_tri", "vs_4_0", &vs_tri);
   MAKE(VertexShader, "vs_quad", "vs_4_0", &vs_quad);
   MAKE(PixelShader, "ps_red", "ps_4_0", &ps_red);
   STEP("compile vs_dwm/ps_dwm");
   if (compile(fn, "vs_dwm", "vs_4_0", &vs_dwm_code))
      return 1;
   TRY("CreateVertexShader vs_dwm", ID3D11Device_CreateVertexShader(dev, ID3D10Blob_GetBufferPointer(vs_dwm_code),
                                                                    ID3D10Blob_GetBufferSize(vs_dwm_code), NULL, &vs_dwm));
   MAKE(PixelShader, "ps_dwm", "ps_4_0", &ps_dwm);
   MAKE(PixelShader, "ps_cb", "ps_4_0", &ps_cb);
   STEP("compile vs_vb");
   if (compile(fn, "vs_vb", "vs_4_0", &vs_vb_code))
      return 1;
   TRY("CreateVertexShader vs_vb", ID3D11Device_CreateVertexShader(dev, ID3D10Blob_GetBufferPointer(vs_vb_code),
                                                                   ID3D10Blob_GetBufferSize(vs_vb_code), NULL, &vs_vb));
   MAKE(PixelShader, "ps_tex", "ps_4_0", &ps_tex);
   if (want_idx)
      MAKE(VertexShader, "vs_tri_idx", "vs_4_0", &vs_tri_idx);
#undef MAKE
   return 0;
}

/* ---- offscreen target ---- */

static ID3D11Texture2D *rt, *staging;
static ID3D11RenderTargetView *rtv;

static int
create_target(void)
{
   D3D11_TEXTURE2D_DESC td = {
      .Width = 64, .Height = 64, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
      .SampleDesc = {1, 0}, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_RENDER_TARGET,
   };
   TRY("CreateTexture2D(rt)", ID3D11Device_CreateTexture2D(dev, &td, NULL, &rt));
   td.Usage = D3D11_USAGE_STAGING;
   td.BindFlags = 0;
   td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
   TRY("CreateTexture2D(staging)", ID3D11Device_CreateTexture2D(dev, &td, NULL, &staging));
   TRY("CreateRenderTargetView", ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)rt, NULL, &rtv));

   ID3D11RasterizerState *rs;
   D3D11_RASTERIZER_DESC rd = {.FillMode = D3D11_FILL_SOLID, .CullMode = D3D11_CULL_NONE, .DepthClipEnable = TRUE};
   TRY("CreateRasterizerState", ID3D11Device_CreateRasterizerState(dev, &rd, &rs));
   ID3D11DeviceContext_RSSetState(imm, rs);
   ID3D11DeviceContext_IASetPrimitiveTopology(imm, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   ID3D11DeviceContext_IASetInputLayout(imm, NULL);
   return 0;
}

static void
bind_target(ID3D11RenderTargetView *v, unsigned w, unsigned h)
{
   D3D11_VIEWPORT vp = {0, 0, (float)w, (float)h, 0, 1};
   ID3D11DeviceContext_RSSetViewports(imm, 1, &vp);
   ID3D11DeviceContext_OMSetRenderTargets(imm, 1, &v, NULL);
}

/* Reads the 64x64 target; fills px[64*64] as 0xAABBGGRR. */
static int
readback(uint32_t *px)
{
   D3D11_MAPPED_SUBRESOURCE m;
   ID3D11DeviceContext_CopyResource(imm, (ID3D11Resource *)staging, (ID3D11Resource *)rt);
   TRY("Map(staging)", ID3D11DeviceContext_Map(imm, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &m));
   for (unsigned y = 0; y < 64; y++)
      memcpy(px + y * 64, (const char *)m.pData + y * m.RowPitch, 64 * 4);
   ID3D11DeviceContext_Unmap(imm, (ID3D11Resource *)staging, 0);
   return 0;
}

static int
expect(const uint32_t *px, unsigned x, unsigned y, uint32_t want, const char *what)
{
   uint32_t got = px[y * 64 + x];
   for (unsigned c = 0; c < 32; c += 8) {
      int d = (int)((got >> c) & 0xff) - (int)((want >> c) & 0xff);
      if (d < -2 || d > 2) {
         out("FAIL %s: pixel (%u,%u) = %08x, expected %08x\n", what, x, y, got, want);
         return 1;
      }
   }
   return 0;
}

static const float clear_blue[4] = {0.0f, 0.0f, 1.0f, 1.0f};

static void
draw_tri(ID3D11RenderTargetView *v, unsigned w, unsigned h, const float *clear)
{
   bind_target(v, w, h);
   ID3D11DeviceContext_ClearRenderTargetView(imm, v, clear);
   ID3D11DeviceContext_VSSetShader(imm, vs_tri, NULL, 0);
   ID3D11DeviceContext_PSSetShader(imm, ps_red, NULL, 0);
   ID3D11DeviceContext_Draw(imm, 3, 0);
}

static int
test_tri(void)
{
   uint32_t px[64 * 64];
   STEP("tri: draw");
   draw_tri(rtv, 64, 64, clear_blue);
   if (readback(px))
      return 1;
   int f = expect(px, 32, 32, 0xff0000ff, "tri inside") | expect(px, 32, 50, 0xff0000ff, "tri lower") |
           expect(px, 1, 1, 0xffff0000, "tri outside") | expect(px, 62, 2, 0xffff0000, "tri outside");
   out("tri: %s\n", f ? "FAIL" : "ok");
   return f;
}

static int
test_quad(void)
{
   uint32_t px[64 * 64];
   const uint32_t texels[4] = {0xff0000ff, 0xff00ff00, 0xffff0000, 0xffffffff}; /* red green / blue white */
   D3D11_TEXTURE2D_DESC td = {
      .Width = 2, .Height = 2, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
      .SampleDesc = {1, 0}, .Usage = D3D11_USAGE_IMMUTABLE, .BindFlags = D3D11_BIND_SHADER_RESOURCE,
   };
   D3D11_SUBRESOURCE_DATA init = {texels, 8, 0};
   ID3D11Texture2D *tex;
   ID3D11ShaderResourceView *srv;
   ID3D11SamplerState *smp;
   D3D11_SAMPLER_DESC sd = {
      .Filter = D3D11_FILTER_MIN_MAG_MIP_POINT, .AddressU = D3D11_TEXTURE_ADDRESS_CLAMP,
      .AddressV = D3D11_TEXTURE_ADDRESS_CLAMP, .AddressW = D3D11_TEXTURE_ADDRESS_CLAMP,
      .ComparisonFunc = D3D11_COMPARISON_NEVER, .MaxLOD = D3D11_FLOAT32_MAX,
   };
   TRY("quad: texture", ID3D11Device_CreateTexture2D(dev, &td, &init, &tex));
   TRY("quad: SRV", ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)tex, NULL, &srv));
   TRY("quad: sampler", ID3D11Device_CreateSamplerState(dev, &sd, &smp));
   STEP("quad: draw");
   bind_target(rtv, 64, 64);
   ID3D11DeviceContext_ClearRenderTargetView(imm, rtv, clear_blue);
   ID3D11DeviceContext_VSSetShader(imm, vs_quad, NULL, 0);
   ID3D11DeviceContext_PSSetShader(imm, ps_tex, NULL, 0);
   ID3D11DeviceContext_PSSetShaderResources(imm, 0, 1, &srv);
   ID3D11DeviceContext_PSSetSamplers(imm, 0, 1, &smp);
   ID3D11DeviceContext_Draw(imm, 6, 0);
   if (readback(px))
      return 1;
   int f = expect(px, 16, 16, texels[0], "quad top-left") | expect(px, 48, 16, texels[1], "quad top-right") |
           expect(px, 16, 48, texels[2], "quad bottom-left") | expect(px, 48, 48, texels[3], "quad bottom-right");
   ID3D11ShaderResourceView *none = NULL;
   ID3D11DeviceContext_PSSetShaderResources(imm, 0, 1, &none);
   ID3D11ShaderResourceView_Release(srv);
   ID3D11SamplerState_Release(smp);
   ID3D11Texture2D_Release(tex);
   out("quad: %s\n", f ? "FAIL" : "ok");
   return f;
}

/* ---- vertex buffer + input layout (DWM draws this way) ---- */

static int
test_vb(void)
{
   const float verts[6] = {0.0f, 0.8f, 0.8f, -0.8f, -0.8f, -0.8f};
   D3D11_BUFFER_DESC bd = {.ByteWidth = sizeof verts, .Usage = D3D11_USAGE_IMMUTABLE,
                           .BindFlags = D3D11_BIND_VERTEX_BUFFER};
   D3D11_SUBRESOURCE_DATA init = {verts, 0, 0};
   D3D11_INPUT_ELEMENT_DESC el = {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 1, 0, D3D11_INPUT_PER_VERTEX_DATA, 0};
   ID3D11Buffer *vb;
   ID3D11InputLayout *il;
   uint32_t px[64 * 64];
   TRY("vb: buffer", ID3D11Device_CreateBuffer(dev, &bd, &init, &vb));
   TRY("vb: input layout", ID3D11Device_CreateInputLayout(dev, &el, 1, ID3D10Blob_GetBufferPointer(vs_vb_code),
                                                          ID3D10Blob_GetBufferSize(vs_vb_code), &il));
   STEP("vb: draw");
   UINT stride = 8, offset = 0;
   bind_target(rtv, 64, 64);
   ID3D11DeviceContext_ClearRenderTargetView(imm, rtv, clear_blue);
   ID3D11DeviceContext_IASetInputLayout(imm, il);
   ID3D11DeviceContext_IASetVertexBuffers(imm, 1, 1, &vb, &stride, &offset);
   ID3D11DeviceContext_VSSetShader(imm, vs_vb, NULL, 0);
   ID3D11DeviceContext_PSSetShader(imm, ps_red, NULL, 0);
   ID3D11DeviceContext_Draw(imm, 3, 0);
   if (readback(px))
      return 1;
   int f = expect(px, 32, 32, 0xff0000ff, "vb inside") | expect(px, 1, 1, 0xffff0000, "vb outside");
   STEP("vb: layout removed, SV_VertexID triangle");
   ID3D11Buffer *none = NULL;
   ID3D11DeviceContext_IASetVertexBuffers(imm, 1, 1, &none, &stride, &offset);
   ID3D11DeviceContext_IASetInputLayout(imm, NULL);
   ID3D11InputLayout_Release(il);
   ID3D11Buffer_Release(vb);
   f |= test_tri();
   out("vb: %s\n", f ? "FAIL" : "ok");
   return f;
}

static int close_to(unsigned a, unsigned b);
static int device_ok(const char *where, HRESULT present_hr);

/* ---- DWM-like state: constant buffers, index buffer, mipped texture updated with
 * UpdateSubresource, scissor, premultiplied blend; offscreen and through a rotating
 * fullscreen swap chain ---- */

struct DwmState {
   ID3D11Buffer *vb, *ib, *cb, *ib6;
   ID3D11InputLayout *il;
   ID3D11Texture2D *tex;
   ID3D11ShaderResourceView *srv;
   ID3D11SamplerState *smp;
   ID3D11BlendState *blend;
   ID3D11RasterizerState *rs;
};

static int
dwm_state(struct DwmState *d)
{
   const float verts[16] = {-1, -1, 0, 1, -1, 1, 0, 0, 1, 1, 1, 0, 1, -1, 1, 1};
   const uint16_t idx[6] = {0, 1, 2, 0, 2, 3};
   const float cbdata[8] = {1, 1, 0, 0, 1, 1, 1, 1};
   D3D11_BUFFER_DESC bd = {.ByteWidth = sizeof verts, .Usage = D3D11_USAGE_IMMUTABLE, .BindFlags = D3D11_BIND_VERTEX_BUFFER};
   D3D11_SUBRESOURCE_DATA init = {verts, 0, 0};
   TRY("dwmlike: vb", ID3D11Device_CreateBuffer(dev, &bd, &init, &d->vb));
   bd.ByteWidth = sizeof idx;
   bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
   init.pSysMem = idx;
   TRY("dwmlike: ib", ID3D11Device_CreateBuffer(dev, &bd, &init, &d->ib));
   {
      const uint16_t idx6[6] = {0, 1, 2, 3, 4, 5};
      init.pSysMem = idx6;
      TRY("dwmlike: ib6", ID3D11Device_CreateBuffer(dev, &bd, &init, &d->ib6));
   }
   bd.ByteWidth = sizeof cbdata;
   bd.Usage = D3D11_USAGE_DEFAULT;
   bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
   TRY("dwmlike: cb", ID3D11Device_CreateBuffer(dev, &bd, NULL, &d->cb));
   ID3D11DeviceContext_UpdateSubresource(imm, (ID3D11Resource *)d->cb, 0, NULL, cbdata, 0, 0);
   D3D11_INPUT_ELEMENT_DESC el[2] = {
      {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
      {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
   };
   TRY("dwmlike: layout", ID3D11Device_CreateInputLayout(dev, el, 2, ID3D10Blob_GetBufferPointer(vs_dwm_code),
                                                         ID3D10Blob_GetBufferSize(vs_dwm_code), &d->il));
   D3D11_TEXTURE2D_DESC td = {
      .Width = 64, .Height = 64, .MipLevels = 2, .ArraySize = 1, .Format = DXGI_FORMAT_B8G8R8A8_UNORM,
      .SampleDesc = {1, 0}, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE,
   };
   TRY("dwmlike: texture", ID3D11Device_CreateTexture2D(dev, &td, NULL, &d->tex));
   static uint32_t texels[64 * 64];
   for (unsigned y = 0; y < 64; y++)
      for (unsigned x = 0; x < 64; x++)
         texels[y * 64 + x] = x < 32 ? 0xffff0000u /* BGRA red */ : 0xff00ff00u /* green */;
   ID3D11DeviceContext_UpdateSubresource(imm, (ID3D11Resource *)d->tex, 0, NULL, texels, 64 * 4, 0);
   TRY("dwmlike: SRV", ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)d->tex, NULL, &d->srv));
   D3D11_SAMPLER_DESC sd = {
      .Filter = D3D11_FILTER_MIN_MAG_MIP_POINT, .AddressU = D3D11_TEXTURE_ADDRESS_CLAMP,
      .AddressV = D3D11_TEXTURE_ADDRESS_CLAMP, .AddressW = D3D11_TEXTURE_ADDRESS_CLAMP,
      .ComparisonFunc = D3D11_COMPARISON_NEVER, .MaxLOD = 0,
   };
   TRY("dwmlike: sampler", ID3D11Device_CreateSamplerState(dev, &sd, &d->smp));
   D3D11_BLEND_DESC bl = {0};
   bl.RenderTarget[0].BlendEnable = TRUE;
   bl.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
   bl.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
   bl.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
   bl.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
   bl.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
   bl.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
   bl.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
   TRY("dwmlike: blend", ID3D11Device_CreateBlendState(dev, &bl, &d->blend));
   D3D11_RASTERIZER_DESC rd = {.FillMode = D3D11_FILL_SOLID, .CullMode = D3D11_CULL_NONE, .DepthClipEnable = TRUE,
                               .ScissorEnable = TRUE};
   TRY("dwmlike: rasterizer", ID3D11Device_CreateRasterizerState(dev, &rd, &d->rs));
   return 0;
}

/* Composes the quad into v (w x h): clear black, scissor to the left 3/4. */
static void
dwm_draw(struct DwmState *d, ID3D11RenderTargetView *v, unsigned w, unsigned h)
{
   const float black[4] = {0, 0, 0, 1};
   UINT stride = 16, offset = 0;
   D3D11_RECT sc = {0, 0, (LONG)(w * 3 / 4), (LONG)h};
   bind_target(v, w, h);
   ID3D11DeviceContext_ClearRenderTargetView(imm, v, black);
   ID3D11DeviceContext_RSSetState(imm, d->rs);
   ID3D11DeviceContext_RSSetScissorRects(imm, 1, &sc);
   ID3D11DeviceContext_OMSetBlendState(imm, d->blend, NULL, 0xffffffff);
   ID3D11DeviceContext_IASetInputLayout(imm, d->il);
   ID3D11DeviceContext_IASetVertexBuffers(imm, 0, 1, &d->vb, &stride, &offset);
   ID3D11DeviceContext_IASetIndexBuffer(imm, d->ib, DXGI_FORMAT_R16_UINT, 0);
   ID3D11DeviceContext_VSSetShader(imm, vs_dwm, NULL, 0);
   ID3D11DeviceContext_VSSetConstantBuffers(imm, 0, 1, &d->cb);
   ID3D11DeviceContext_PSSetShader(imm, ps_dwm, NULL, 0);
   ID3D11DeviceContext_PSSetConstantBuffers(imm, 0, 1, &d->cb);
   ID3D11DeviceContext_PSSetShaderResources(imm, 0, 1, &d->srv);
   ID3D11DeviceContext_PSSetSamplers(imm, 0, 1, &d->smp);
   ID3D11DeviceContext_DrawIndexed(imm, 6, 0, 0);
}

static void
dwm_unbind(void)
{
   ID3D11Buffer *nb = NULL;
   ID3D11ShaderResourceView *ns = NULL;
   UINT z = 0;
   ID3D11DeviceContext_IASetVertexBuffers(imm, 0, 1, &nb, &z, &z);
   ID3D11DeviceContext_IASetIndexBuffer(imm, NULL, DXGI_FORMAT_R16_UINT, 0);
   ID3D11DeviceContext_IASetInputLayout(imm, NULL);
   ID3D11DeviceContext_PSSetShaderResources(imm, 0, 1, &ns);
   ID3D11DeviceContext_OMSetBlendState(imm, NULL, NULL, 0xffffffff);
   ID3D11DeviceContext_RSSetState(imm, NULL);
}

/* Expects in a BGRA or RGBA 32-bit image: red at 1/4 width, green at 0.6, black at 0.9 (scissored). */
static int
dwm_expect(const uint8_t *img, unsigned pitch, unsigned w, unsigned h, int bgra, const char *what)
{
   const unsigned xs[3] = {w / 4, w * 6 / 10, w * 9 / 10};
   const unsigned want[3][3] = {{0xff, 0, 0}, {0, 0xff, 0}, {0, 0, 0}}; /* R G B */
   int f = 0;
   for (unsigned i = 0; i < 3; i++) {
      const uint8_t *p = img + (size_t)(h / 2) * pitch + xs[i] * 4;
      unsigned r = bgra ? p[2] : p[0], g = p[1], b = bgra ? p[0] : p[2];
      if (!close_to(r, want[i][0]) || !close_to(g, want[i][1]) || !close_to(b, want[i][2])) {
         out("FAIL %s: x=%u R%02x G%02x B%02x, expected R%02x G%02x B%02x\n", what, xs[i], r, g, b, want[i][0],
             want[i][1], want[i][2]);
         f = 1;
      }
   }
   return f;
}

/* One feature at a time, each against the known-good SV_VertexID quad (vs_quad) with a red or
 * texture shader, so a failing part names the feature. Results at the centre of a 64x64 target. */
static int
dwm_part(const char *name, uint32_t want, void (*setup)(struct DwmState *), struct DwmState *d,
         ID3D11PixelShader *ps, int indexed)
{
   uint32_t px[64 * 64];
   const float black[4] = {0, 0, 0, 1};
   STEP(name);
   bind_target(rtv, 64, 64);
   ID3D11DeviceContext_ClearRenderTargetView(imm, rtv, black);
   ID3D11DeviceContext_IASetInputLayout(imm, NULL);
   ID3D11DeviceContext_VSSetShader(imm, vs_quad, NULL, 0);
   ID3D11DeviceContext_PSSetShader(imm, ps, NULL, 0);
   if (setup)
      setup(d);
   if (indexed)
      ID3D11DeviceContext_DrawIndexed(imm, 6, 0, 0);
   else
      ID3D11DeviceContext_Draw(imm, 6, 0);
   dwm_unbind();
   if (readback(px))
      return 1;
   int f = expect(px, 32, 32, want, name);
   out("  part %-28s %s\n", name, f ? "FAIL" : "ok");
   return f;
}

static struct DwmState *g_dwm;
static ID3D11Buffer *g_cb_immutable;
static void set_cb_updated(struct DwmState *d) { ID3D11DeviceContext_PSSetConstantBuffers(imm, 0, 1, &d->cb); }
static void set_cb_immutable(struct DwmState *d) { ID3D11DeviceContext_PSSetConstantBuffers(imm, 0, 1, &g_cb_immutable); }
static void set_ib(struct DwmState *d)
{
   ID3D11DeviceContext_IASetIndexBuffer(imm, d->ib6, DXGI_FORMAT_R16_UINT, 0);
}
static void set_scissor(struct DwmState *d)
{
   D3D11_RECT sc = {0, 0, 48, 64};
   ID3D11DeviceContext_RSSetState(imm, d->rs);
   ID3D11DeviceContext_RSSetScissorRects(imm, 1, &sc);
}
static void set_blend(struct DwmState *d) { ID3D11DeviceContext_OMSetBlendState(imm, d->blend, NULL, 0xffffffff); }
static void set_mip_texture(struct DwmState *d)
{
   ID3D11DeviceContext_PSSetShaderResources(imm, 0, 1, &d->srv);
   ID3D11DeviceContext_PSSetSamplers(imm, 0, 1, &d->smp);
}

static int
test_dwmlike(unsigned frames)
{
   struct DwmState d = {0};
   uint32_t px[64 * 64];
   if (dwm_state(&d))
      return 1;
   g_dwm = &d;
   {
      const float cbdata[8] = {1, 1, 0, 0, 1, 1, 1, 1};
      D3D11_BUFFER_DESC bd = {.ByteWidth = sizeof cbdata, .Usage = D3D11_USAGE_IMMUTABLE,
                              .BindFlags = D3D11_BIND_CONSTANT_BUFFER};
      D3D11_SUBRESOURCE_DATA init = {cbdata, 0, 0};
      TRY("dwmlike: immutable cb", ID3D11Device_CreateBuffer(dev, &bd, &init, &g_cb_immutable));
   }
   /* Bisect: each feature alone. White = the CB tint, red = ps_red, red at the centre (x=32 is
    * the right half of the texture: green) for the texture. */
   int parts = 0;
   /* Is the data in the constant buffer at all? Read it back through a staging buffer. */
   {
      D3D11_BUFFER_DESC bd = {.ByteWidth = 32, .Usage = D3D11_USAGE_STAGING, .CPUAccessFlags = D3D11_CPU_ACCESS_READ};
      ID3D11Buffer *st;
      D3D11_MAPPED_SUBRESOURCE m;
      int ok = 0;
      if (SUCCEEDED(ID3D11Device_CreateBuffer(dev, &bd, NULL, &st))) {
         ID3D11DeviceContext_CopyResource(imm, (ID3D11Resource *)st, (ID3D11Resource *)g_cb_immutable);
         if (SUCCEEDED(ID3D11DeviceContext_Map(imm, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0, &m))) {
            const float *f = m.pData;
            out("  constant buffer contents through a copy: %.2f %.2f %.2f %.2f | %.2f %.2f %.2f %.2f\n", f[0], f[1],
                f[2], f[3], f[4], f[5], f[6], f[7]);
            ok = f[0] == 1 && f[4] == 1 && f[7] == 1;
            ID3D11DeviceContext_Unmap(imm, (ID3D11Resource *)st, 0);
         }
         ID3D11Buffer_Release(st);
      }
      out("  part %-28s %s\n", "constant buffer data (copy)", ok ? "ok" : "FAIL");
      parts += !ok;
   }
   parts += dwm_part("baseline (ps_red, Draw)", 0xff0000ff, NULL, &d, ps_red, 0);
   parts += dwm_part("DrawIndexed (index buffer)", 0xff0000ff, set_ib, &d, ps_red, 1);
   parts += dwm_part("scissor (left 48 of 64)", 0xff0000ff, set_scissor, &d, ps_red, 0);
   parts += dwm_part("premultiplied blend", 0xff0000ff, set_blend, &d, ps_red, 0);
   parts += dwm_part("constant buffer, immutable", 0xffffffff, set_cb_immutable, &d, ps_cb, 0);
   parts += dwm_part("constant buffer, UpdateSubresource", 0xffffffff, set_cb_updated, &d, ps_cb, 0);
   parts += dwm_part("2-level texture, UpdateSubresource", 0xff00ff00, set_mip_texture, &d, ps_tex, 0);
   out("dwmlike parts: %d failing\n", parts);
   STEP("dwmlike: offscreen");
   dwm_draw(&d, rtv, 64, 64);
   if (readback(px))
      return 1;
   int f = parts | dwm_expect((const uint8_t *)px, 64 * 4, 64, 64, 0, "dwmlike offscreen");

   /* The same through an exclusive-fullscreen sequential swap chain (primaries + rotation):
    * after each Present the new back buffer is the previous frame (sequential), so it must hold
    * the composed picture too. */
   STEP("dwmlike: fullscreen window");
   WNDCLASSW wc = {.lpfnWndProc = DefWindowProcW, .hInstance = GetModuleHandleW(NULL), .lpszClassName = L"rsidwml"};
   RegisterClassW(&wc);
   HWND hwnd = CreateWindowExW(WS_EX_TOPMOST, wc.lpszClassName, L"dwmlike", WS_POPUP | WS_VISIBLE, 0, 0, 640, 480,
                               NULL, NULL, wc.hInstance, NULL);
   DXGI_SWAP_CHAIN_DESC1 sd = {
      .Format = DXGI_FORMAT_B8G8R8A8_UNORM, .SampleDesc = {1, 0}, .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT,
      .BufferCount = 2, .SwapEffect = DXGI_SWAP_EFFECT_SEQUENTIAL,
   };
   IDXGISwapChain1 *fs;
   TRY("dwmlike: swapchain", IDXGIFactory2_CreateSwapChainForHwnd(factory, (IUnknown *)dev, hwnd, &sd, NULL, NULL, &fs));
   HRESULT hr = IDXGISwapChain1_SetFullscreenState(fs, TRUE, NULL);
   if (SUCCEEDED(hr))
      IDXGISwapChain1_ResizeBuffers(fs, 0, 0, 0, DXGI_FORMAT_UNKNOWN, 0);
   DXGI_SWAP_CHAIN_DESC1 got;
   IDXGISwapChain1_GetDesc1(fs, &got);
   out("dwmlike: swap chain %ux%u %s\n", got.Width, got.Height, SUCCEEDED(hr) ? "exclusive fullscreen" : "windowed");
   for (unsigned n = 0; n < frames && !f; n++) {
      ID3D11Texture2D *bb;
      ID3D11RenderTargetView *v;
      if (FAILED(IDXGISwapChain1_GetBuffer(fs, 0, &IID_ID3D11Texture2D, (void **)&bb)) ||
          FAILED(ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)bb, NULL, &v))) {
         f = 1;
         break;
      }
      if (n == frames - 1) {
         /* The back buffer now holds the previous frame (sequential): check it. */
         D3D11_TEXTURE2D_DESC td;
         ID3D11Texture2D *st;
         ID3D11Texture2D_GetDesc(bb, &td);
         td.Usage = D3D11_USAGE_STAGING;
         td.BindFlags = 0;
         td.MiscFlags = 0;
         td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
         if (SUCCEEDED(ID3D11Device_CreateTexture2D(dev, &td, NULL, &st))) {
            D3D11_MAPPED_SUBRESOURCE m;
            ID3D11DeviceContext_CopyResource(imm, (ID3D11Resource *)st, (ID3D11Resource *)bb);
            if (SUCCEEDED(ID3D11DeviceContext_Map(imm, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0, &m))) {
               f |= dwm_expect((const uint8_t *)m.pData, m.RowPitch, td.Width, td.Height, 1,
                               "dwmlike rotated back buffer");
               ID3D11DeviceContext_Unmap(imm, (ID3D11Resource *)st, 0);
            }
            ID3D11Texture2D_Release(st);
         }
      }
      dwm_draw(&d, v, got.Width, got.Height);
      ID3D11RenderTargetView_Release(v);
      ID3D11Texture2D_Release(bb);
      hr = IDXGISwapChain1_Present(fs, 1, 0);
      PROGRESS();
      if (FAILED(hr) && !device_ok("dwmlike Present", hr))
         f = 1;
   }
   dwm_unbind();
   IDXGISwapChain1_SetFullscreenState(fs, FALSE, NULL);
   IDXGISwapChain1_Release(fs);
   DestroyWindow(hwnd);
   ID3D11ShaderResourceView_Release(d.srv);
   ID3D11Texture2D_Release(d.tex);
   ID3D11SamplerState_Release(d.smp);
   ID3D11BlendState_Release(d.blend);
   ID3D11RasterizerState_Release(d.rs);
   ID3D11InputLayout_Release(d.il);
   ID3D11Buffer_Release(d.vb);
   ID3D11Buffer_Release(d.ib);
   ID3D11Buffer_Release(d.cb);
   ID3D11Buffer_Release(d.ib6);
   ID3D11Buffer_Release(g_cb_immutable);
   out("dwmlike: %s\n", f ? "FAIL" : "ok");
   return f;
}

/* ---- shared surface (DWM redirection style) ---- */

static int
test_share(void)
{
   const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
   D3D11_TEXTURE2D_DESC td = {
      .Width = 64, .Height = 64, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_B8G8R8A8_UNORM,
      .SampleDesc = {1, 0}, .Usage = D3D11_USAGE_DEFAULT,
      .BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, .MiscFlags = D3D11_RESOURCE_MISC_SHARED,
   };
   ID3D11Texture2D *shared, *opened, *stage2;
   ID3D11RenderTargetView *v;
   IDXGIResource *dr;
   HANDLE h = NULL;
   ID3D11Device *dev2;
   ID3D11DeviceContext *imm2;
   D3D_FEATURE_LEVEL got;

   TRY("share: create shared texture", ID3D11Device_CreateTexture2D(dev, &td, NULL, &shared));
   TRY("share: RTV", ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)shared, NULL, &v));
   const float c[4] = {0.25f, 0.5f, 0.75f, 1.0f};
   STEP("share: clear + flush on device 1");
   ID3D11DeviceContext_ClearRenderTargetView(imm, v, c);
   ID3D11DeviceContext_Flush(imm);
   TRY("share: GetSharedHandle", ID3D11Texture2D_QueryInterface(shared, &IID_IDXGIResource, (void **)&dr));
   TRY("share: GetSharedHandle", IDXGIResource_GetSharedHandle(dr, &h));
   TRY("share: second device", D3D11CreateDevice((IDXGIAdapter *)adapter, D3D_DRIVER_TYPE_UNKNOWN, NULL, 0, levels, 2,
                                                 D3D11_SDK_VERSION, &dev2, &got, &imm2));
   TRY("share: OpenSharedResource", ID3D11Device_OpenSharedResource(dev2, h, &IID_ID3D11Texture2D, (void **)&opened));
   td.Usage = D3D11_USAGE_STAGING;
   td.BindFlags = 0;
   td.MiscFlags = 0;
   td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
   TRY("share: staging on device 2", ID3D11Device_CreateTexture2D(dev2, &td, NULL, &stage2));
   STEP("share: copy on device 2");
   ID3D11DeviceContext_CopyResource(imm2, (ID3D11Resource *)stage2, (ID3D11Resource *)opened);
   D3D11_MAPPED_SUBRESOURCE m;
   TRY("share: Map on device 2", ID3D11DeviceContext_Map(imm2, (ID3D11Resource *)stage2, 0, D3D11_MAP_READ, 0, &m));
   uint32_t px[64 * 64];
   for (unsigned y = 0; y < 64; y++)
      memcpy(px + y * 64, (const char *)m.pData + y * m.RowPitch, 64 * 4);
   ID3D11DeviceContext_Unmap(imm2, (ID3D11Resource *)stage2, 0);
   int f = expect(px, 0, 0, 0xff4080bf, "share") | expect(px, 63, 63, 0xff4080bf, "share");
   STEP("share: release");
   ID3D11Texture2D_Release(stage2);
   ID3D11Texture2D_Release(opened);
   ID3D11DeviceContext_Release(imm2);
   ID3D11Device_Release(dev2);
   IDXGIResource_Release(dr);
   ID3D11RenderTargetView_Release(v);
   ID3D11Texture2D_Release(shared);
   out("share: %s\n", f ? "FAIL" : "ok");
   return f;
}

/* ---- DWM-style composition (two processes) ---- */

/* The producer: render once into a shared surface, publish the handle in a named file mapping,
 * stay alive until the consumer signals the done event (a shared surface dies with its last user). */
static int
dwm_producer(void)
{
   D3D11_TEXTURE2D_DESC td = {
      .Width = 256, .Height = 256, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_B8G8R8A8_UNORM,
      .SampleDesc = {1, 0}, .Usage = D3D11_USAGE_DEFAULT,
      .BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, .MiscFlags = D3D11_RESOURCE_MISC_SHARED,
   };
   ID3D11Texture2D *tex;
   ID3D11RenderTargetView *v;
   IDXGIResource *dr;
   HANDLE h = NULL;
   TRY("producer: shared surface", ID3D11Device_CreateTexture2D(dev, &td, NULL, &tex));
   TRY("producer: RTV", ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)tex, NULL, &v));
   STEP("producer: render + flush");
   draw_tri(v, 256, 256, clear_blue);
   ID3D11DeviceContext_Flush(imm);
   TRY("producer: handle", ID3D11Texture2D_QueryInterface(tex, &IID_IDXGIResource, (void **)&dr));
   TRY("producer: handle", IDXGIResource_GetSharedHandle(dr, &h));
   HANDLE map = OpenFileMappingA(FILE_MAP_WRITE, FALSE, "Local\\rsid3d11draw-dwm");
   HANDLE done = OpenEventA(SYNCHRONIZE, FALSE, "Local\\rsid3d11draw-dwm-done");
   uint64_t *slot = map ? (uint64_t *)MapViewOfFile(map, FILE_MAP_WRITE, 0, 0, 8) : NULL;
   if (!slot || !done) {
      out("FAIL producer: no rendezvous with the consumer\n");
      return 1;
   }
   *slot = (uint64_t)(uintptr_t)h;
   out("producer: published handle %p\n", h);
   for (unsigned i = 0; i < 600 && WaitForSingleObject(done, 1000) == WAIT_TIMEOUT; i++)
      PROGRESS(); /* the consumer owns the time budget; keep the watchdog quiet */
   ID3D11RenderTargetView_Release(v);
   IDXGIResource_Release(dr);
   ID3D11Texture2D_Release(tex);
   return 0;
}

static int run_frames(unsigned count, unsigned seconds);
static int device_ok(const char *where, HRESULT present_hr);
static int create_swapchain(void);
static IDXGISwapChain1 *swap;
static ID3D11RenderTargetView *bb_rtv;

static int
test_dwm(unsigned frames)
{
   char exe[MAX_PATH], cmd[MAX_PATH + 64];
   GetModuleFileNameA(NULL, exe, MAX_PATH);
   HANDLE map = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 8, "Local\\rsid3d11draw-dwm");
   HANDLE done = CreateEventA(NULL, TRUE, FALSE, "Local\\rsid3d11draw-dwm-done");
   volatile uint64_t *slot = map ? (volatile uint64_t *)MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, 8) : NULL;
   if (!slot || !done) {
      out("FAIL dwm: rendezvous objects\n");
      return 1;
   }
   *slot = 0;
   snprintf(cmd, sizeof cmd, "\"%s\" dwm-producer", exe);
   STARTUPINFOA si = {.cb = sizeof si};
   PROCESS_INFORMATION pi;
   STEP("dwm: start the producer process");
   if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
      out("FAIL dwm: CreateProcess %lu\n", GetLastError());
      return 1;
   }
   ULONGLONG end = GetTickCount64() + 15000;
   while (!*slot && GetTickCount64() < end) {
      if (WaitForSingleObject(pi.hProcess, 50) == WAIT_OBJECT_0)
         break;
      PROGRESS();
   }
   if (!*slot) {
      out("FAIL dwm: the producer published no handle (see rsid3d11draw-producer.txt)\n");
      TerminateProcess(pi.hProcess, 1);
      return 1;
   }
   HANDLE h = (HANDLE)(uintptr_t)*slot;
   ID3D11Texture2D *opened;
   ID3D11ShaderResourceView *srv;
   ID3D11SamplerState *smp;
   D3D11_SAMPLER_DESC sd = {
      .Filter = D3D11_FILTER_MIN_MAG_MIP_POINT, .AddressU = D3D11_TEXTURE_ADDRESS_CLAMP,
      .AddressV = D3D11_TEXTURE_ADDRESS_CLAMP, .AddressW = D3D11_TEXTURE_ADDRESS_CLAMP,
      .ComparisonFunc = D3D11_COMPARISON_NEVER, .MaxLOD = D3D11_FLOAT32_MAX,
   };
   int f = 0;
   STEP("dwm: open the producer's surface");
   HRESULT hr = ID3D11Device_OpenSharedResource(dev, h, &IID_ID3D11Texture2D, (void **)&opened);
   if (FAILED(hr)) {
      out("FAIL dwm: OpenSharedResource 0x%08lx\n", (unsigned long)hr);
      f = 1;
      goto out_proc;
   }
   if (FAILED(ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)opened, NULL, &srv)) ||
       FAILED(ID3D11Device_CreateSamplerState(dev, &sd, &smp))) {
      out("FAIL dwm: SRV/sampler\n");
      f = 1;
      goto out_proc;
   }
   if (!swap && create_swapchain()) {
      f = 1;
      goto out_proc;
   }
   STEP("dwm: compose");
   for (unsigned n = 0; n < frames; n++) {
      ID3D11RenderTargetView *target = (n == frames - 1) ? rtv : bb_rtv;
      unsigned wh = target == rtv ? 64 : 256;
      bind_target(target, wh, wh);
      ID3D11DeviceContext_ClearRenderTargetView(imm, target, clear_blue);
      ID3D11DeviceContext_VSSetShader(imm, vs_quad, NULL, 0);
      ID3D11DeviceContext_PSSetShader(imm, ps_tex, NULL, 0);
      ID3D11DeviceContext_PSSetShaderResources(imm, 0, 1, &srv);
      ID3D11DeviceContext_PSSetSamplers(imm, 0, 1, &smp);
      ID3D11DeviceContext_Draw(imm, 6, 0);
      if (target == bb_rtv) {
         hr = IDXGISwapChain1_Present(swap, 0, 0);
         PROGRESS();
         if (FAILED(hr) && !device_ok("dwm Present", hr)) {
            f = 1;
            break;
         }
      }
   }
   if (!f) {
      uint32_t px[64 * 64];
      f = readback(px) || expect(px, 32, 32, 0xff0000ff, "dwm composed (producer's triangle)") ||
          expect(px, 1, 1, 0xffff0000, "dwm composed (producer's clear)");
   }
   {
      ID3D11ShaderResourceView *none = NULL;
      ID3D11DeviceContext_PSSetShaderResources(imm, 0, 1, &none);
      ID3D11ShaderResourceView_Release(srv);
      ID3D11SamplerState_Release(smp);
      ID3D11Texture2D_Release(opened);
   }
out_proc:
   SetEvent(done);
   WaitForSingleObject(pi.hProcess, 10000);
   DWORD code = 1;
   GetExitCodeProcess(pi.hProcess, &code);
   if (code)
      out("dwm: producer exit code %lu\n", code), f = 1;
   CloseHandle(pi.hProcess);
   CloseHandle(pi.hThread);
   out("dwm: %s (%u frames)\n", f ? "FAIL" : "ok", frames);
   return f;
}

/* ---- exclusive fullscreen: primaries, SetDisplayMode, rotation ---- */

static int
test_fullscreen(unsigned frames)
{
   STEP("fullscreen: window");
   WNDCLASSW wc = {.lpfnWndProc = DefWindowProcW, .hInstance = GetModuleHandleW(NULL), .lpszClassName = L"rsifs"};
   RegisterClassW(&wc);
   HWND hwnd = CreateWindowExW(WS_EX_TOPMOST, wc.lpszClassName, L"rsid3d11draw fullscreen", WS_POPUP | WS_VISIBLE,
                               0, 0, 640, 480, NULL, NULL, wc.hInstance, NULL);
   if (!hwnd) {
      out("FAIL fullscreen: window\n");
      return 1;
   }
   DXGI_SWAP_CHAIN_DESC1 sd = {
      .Width = 0, .Height = 0, .Format = DXGI_FORMAT_B8G8R8A8_UNORM, .SampleDesc = {1, 0},
      .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, .BufferCount = 2, .SwapEffect = DXGI_SWAP_EFFECT_SEQUENTIAL,
   };
   IDXGISwapChain1 *fs;
   TRY("fullscreen: swapchain", IDXGIFactory2_CreateSwapChainForHwnd(factory, (IUnknown *)dev, hwnd, &sd, NULL, NULL, &fs));
   HRESULT hr = IDXGISwapChain1_SetFullscreenState(fs, TRUE, NULL);
   out("fullscreen: SetFullscreenState 0x%08lx\n", (unsigned long)hr);
   DXGI_SWAP_CHAIN_DESC1 got;
   IDXGISwapChain1_GetDesc1(fs, &got);
   if (SUCCEEDED(hr))
      TRY("fullscreen: ResizeBuffers to the mode", IDXGISwapChain1_ResizeBuffers(fs, 0, 0, 0, DXGI_FORMAT_UNKNOWN, 0));
   IDXGISwapChain1_GetDesc1(fs, &got);
   out("fullscreen: %ux%u, %s\n", got.Width, got.Height, SUCCEEDED(hr) ? "exclusive" : "windowed (not exclusive)");

   const float colours[4][4] = {{1, 0, 0, 1}, {0, 1, 0, 1}, {0, 0, 1, 1}, {1, 1, 1, 1}};
   int f = 0;
   STEP("fullscreen: frames");
   for (unsigned n = 0; n < frames && !f; n++) {
      ID3D11Texture2D *bb;
      ID3D11RenderTargetView *v;
      if (FAILED(IDXGISwapChain1_GetBuffer(fs, 0, &IID_ID3D11Texture2D, (void **)&bb)) ||
          FAILED(ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)bb, NULL, &v))) {
         out("FAIL fullscreen: back buffer at frame %u\n", n);
         f = 1;
         break;
      }
      /* A full-screen colour and a triangle in another colour, both changing every 30 frames:
       * at least three colours on the scan-out, which is what the picture verdict counts. */
      ID3D11DeviceContext_ClearRenderTargetView(imm, v, colours[(n / 30) % 4]);
      draw_tri(v, got.Width, got.Height, colours[(n / 30 + 2) % 4]);
      ID3D11RenderTargetView_Release(v);
      ID3D11Texture2D_Release(bb);
      hr = IDXGISwapChain1_Present(fs, 1, 0);
      PROGRESS();
      if (FAILED(hr) && !device_ok("fullscreen Present", hr))
         f = 1;
   }
   IDXGISwapChain1_SetFullscreenState(fs, FALSE, NULL);
   IDXGISwapChain1_Release(fs);
   DestroyWindow(hwnd);
   out("fullscreen: %s (%u frames)\n", f ? "FAIL" : "ok", frames);
   return f;
}

/* ---- screen readback gate ---- */

/* Ps4GpuPictureNow += 1 in every state generation's Data key (the KMD dumps the picture on a change). */
static void
poke_picture_dump(void)
{
   HKEY gens;
   if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SYSTEM\\CurrentControlSet\\Services\\ps4gpu\\SharedState\\StateV2\\Generations",
                     0, KEY_READ, &gens) != ERROR_SUCCESS) {
      out("screen: no KMD state key for the picture dump\n");
      return;
   }
   char name[256];
   for (DWORD i = 0, n = sizeof name; RegEnumKeyExA(gens, i, name, &n, NULL, NULL, NULL, NULL) == ERROR_SUCCESS;
        i++, n = sizeof name) {
      char sub[300];
      HKEY data;
      snprintf(sub, sizeof sub, "%s\\Data", name);
      if (RegOpenKeyExA(gens, sub, 0, KEY_READ | KEY_SET_VALUE, &data) != ERROR_SUCCESS)
         continue;
      DWORD v = 0, size = sizeof v;
      RegQueryValueExA(data, "Ps4GpuPictureNow", NULL, NULL, (BYTE *)&v, &size);
      v++;
      LONG e = RegSetValueExA(data, "Ps4GpuPictureNow", 0, REG_DWORD, (const BYTE *)&v, sizeof v);
      out("screen: Ps4GpuPictureNow = %lu in %s (%ld)\n", v, name, e);
      RegCloseKey(data);
   }
   RegCloseKey(gens);
}

static int
close_to(unsigned a, unsigned b)
{
   return a + 8 >= b && b + 8 >= a;
}

static int
test_screen(void)
{
   const int w = GetSystemMetrics(SM_CXSCREEN), h = GetSystemMetrics(SM_CYSCREEN);
   STEP("screen: full-screen window");
   WNDCLASSW wc = {.lpfnWndProc = DefWindowProcW, .hInstance = GetModuleHandleW(NULL), .lpszClassName = L"rsiscr"};
   RegisterClassW(&wc);
   HWND hwnd = CreateWindowExW(WS_EX_TOPMOST, wc.lpszClassName, L"rsid3d11draw screen", WS_POPUP | WS_VISIBLE, 0, 0, w,
                               h, NULL, NULL, wc.hInstance, NULL);
   if (!hwnd) {
      out("FAIL screen: window\n");
      return 1;
   }
   DXGI_SWAP_CHAIN_DESC1 sd = {
      .Width = (UINT)w, .Height = (UINT)h, .Format = DXGI_FORMAT_B8G8R8A8_UNORM, .SampleDesc = {1, 0},
      .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, .BufferCount = 2, .SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD,
   };
   IDXGISwapChain1 *sc;
   TRY("screen: swapchain", IDXGIFactory2_CreateSwapChainForHwnd(factory, (IUnknown *)dev, hwnd, &sd, NULL, NULL, &sc));
   ID3D11Texture2D *bb;
   ID3D11RenderTargetView *v;
   TRY("screen: back buffer", IDXGISwapChain1_GetBuffer(sc, 0, &IID_ID3D11Texture2D, (void **)&bb));
   TRY("screen: RTV", ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)bb, NULL, &v));
   const float magenta[4] = {1, 0, 1, 1};
   STEP("screen: present magenta for 2 s");
   for (ULONGLONG end = GetTickCount64() + 2000; GetTickCount64() < end;) {
      ID3D11DeviceContext_ClearRenderTargetView(imm, v, magenta);
      HRESULT hr = IDXGISwapChain1_Present(sc, 1, 0);
      PROGRESS();
      if (FAILED(hr) && !device_ok("screen Present", hr))
         return 1;
      MSG msg;
      while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE))
         DispatchMessageW(&msg);
   }
   /* GPU view of the back buffer: did the clear land, as radeonsi sees it? */
   int gpu_ok = 0;
   {
      D3D11_TEXTURE2D_DESC td;
      ID3D11Texture2D_GetDesc(bb, &td);
      td.Usage = D3D11_USAGE_STAGING;
      td.BindFlags = 0;
      td.MiscFlags = 0;
      td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      ID3D11Texture2D *st;
      ID3D11DeviceContext_ClearRenderTargetView(imm, v, magenta);
      if (SUCCEEDED(ID3D11Device_CreateTexture2D(dev, &td, NULL, &st))) {
         D3D11_MAPPED_SUBRESOURCE m;
         ID3D11DeviceContext_CopyResource(imm, (ID3D11Resource *)st, (ID3D11Resource *)bb);
         if (SUCCEEDED(ID3D11DeviceContext_Map(imm, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0, &m))) {
            const uint8_t *p = (const uint8_t *)m.pData + (td.Height / 2) * m.RowPitch + (td.Width / 2) * 4;
            out("screen: back buffer through radeonsi: centre B%02x G%02x R%02x\n", p[0], p[1], p[2]);
            gpu_ok = close_to(p[0], 0xff) && close_to(p[1], 0) && close_to(p[2], 0xff);
            ID3D11DeviceContext_Unmap(imm, (ID3D11Resource *)st, 0);
         }
         ID3D11Texture2D_Release(st);
      }
      IDXGISwapChain1_Present(sc, 1, 0);
   }
   if (!gpu_ok)
      out("screen: the back buffer itself is not magenta through radeonsi: rendering, not presentation\n");
   poke_picture_dump();

   /* Desktop duplication: what the compositor presents to output 0. */
   int dup_ok = -1; /* -1 unavailable */
   STEP("screen: desktop duplication");
   {
      IDXGIOutput *o;
      IDXGIOutput1 *o1;
      IDXGIOutputDuplication *dup;
      if (IDXGIAdapter1_EnumOutputs(adapter, 0, &o) == S_OK) {
         if (SUCCEEDED(IDXGIOutput_QueryInterface(o, &IID_IDXGIOutput1, (void **)&o1))) {
            HRESULT hr = IDXGIOutput1_DuplicateOutput(o1, (IUnknown *)dev, &dup);
            if (SUCCEEDED(hr)) {
               for (int tries = 0; tries < 20 && dup_ok < 0; tries++) {
                  DXGI_OUTDUPL_FRAME_INFO fi;
                  IDXGIResource *fr;
                  ID3D11DeviceContext_ClearRenderTargetView(imm, v, magenta);
                  IDXGISwapChain1_Present(sc, 1, 0);
                  PROGRESS();
                  hr = IDXGIOutputDuplication_AcquireNextFrame(dup, 500, &fi, &fr);
                  if (hr == DXGI_ERROR_WAIT_TIMEOUT)
                     continue;
                  if (FAILED(hr)) {
                     out("screen: AcquireNextFrame 0x%08lx\n", (unsigned long)hr);
                     break;
                  }
                  ID3D11Texture2D *t;
                  if (SUCCEEDED(IDXGIResource_QueryInterface(fr, &IID_ID3D11Texture2D, (void **)&t))) {
                     D3D11_TEXTURE2D_DESC td;
                     ID3D11Texture2D_GetDesc(t, &td);
                     td.Usage = D3D11_USAGE_STAGING;
                     td.BindFlags = 0;
                     td.MiscFlags = 0;
                     td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                     ID3D11Texture2D *st;
                     if (SUCCEEDED(ID3D11Device_CreateTexture2D(dev, &td, NULL, &st))) {
                        D3D11_MAPPED_SUBRESOURCE m;
                        ID3D11DeviceContext_CopyResource(imm, (ID3D11Resource *)st, (ID3D11Resource *)t);
                        if (SUCCEEDED(ID3D11DeviceContext_Map(imm, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0, &m))) {
                           const uint8_t *p = (const uint8_t *)m.pData + (td.Height / 2) * m.RowPitch + (td.Width / 2) * 4;
                           out("screen: duplication %ux%u fmt %u centre B%02x G%02x R%02x\n", td.Width, td.Height,
                               td.Format, p[0], p[1], p[2]);
                           dup_ok = close_to(p[0], 0xff) && close_to(p[1], 0) && close_to(p[2], 0xff);
                           ID3D11DeviceContext_Unmap(imm, (ID3D11Resource *)st, 0);
                        }
                        ID3D11Texture2D_Release(st);
                     }
                     ID3D11Texture2D_Release(t);
                  }
                  IDXGIResource_Release(fr);
                  IDXGIOutputDuplication_ReleaseFrame(dup);
               }
               IDXGIOutputDuplication_Release(dup);
            } else {
               out("screen: DuplicateOutput 0x%08lx (no duplication)\n", (unsigned long)hr);
            }
            IDXGIOutput1_Release(o1);
         }
         IDXGIOutput_Release(o);
      } else {
         out("screen: adapter has no output 0\n");
      }
   }

   /* GDI: the screen DC. */
   STEP("screen: GDI GetPixel");
   int gdi_ok;
   {
      HDC dc = GetDC(NULL);
      COLORREF c = GetPixel(dc, w / 2, h / 2);
      ReleaseDC(NULL, dc);
      out("screen: GDI centre R%02x G%02x B%02x\n", GetRValue(c), GetGValue(c), GetBValue(c));
      gdi_ok = c != CLR_INVALID && close_to(GetRValue(c), 0xff) && close_to(GetGValue(c), 0) && close_to(GetBValue(c), 0xff);
   }

   ID3D11RenderTargetView_Release(v);
   ID3D11Texture2D_Release(bb);
   IDXGISwapChain1_Release(sc);
   DestroyWindow(hwnd);
   const int ok = dup_ok >= 0 ? dup_ok : gdi_ok;
   out("screen: %s (duplication %s, GDI %s)\n", ok ? "ok" : "FAIL",
       dup_ok < 0 ? "unavailable" : dup_ok ? "magenta" : "NOT magenta", gdi_ok ? "magenta" : "NOT magenta");
   return !ok;
}

/* ---- swapchain loop ---- */

static int
create_swapchain(void)
{
   STEP("hidden window");
   WNDCLASSW wc = {.lpfnWndProc = DefWindowProcW, .hInstance = GetModuleHandleW(NULL), .lpszClassName = L"rsid3d11draw"};
   RegisterClassW(&wc);
   HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"rsid3d11draw", WS_OVERLAPPEDWINDOW, 0, 0, 256, 256, NULL, NULL,
                               wc.hInstance, NULL);
   if (!hwnd) {
      out("FAIL CreateWindow\n");
      return 1;
   }
   DXGI_SWAP_CHAIN_DESC1 sd = {
      .Width = 256, .Height = 256, .Format = DXGI_FORMAT_B8G8R8A8_UNORM, .SampleDesc = {1, 0},
      .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, .BufferCount = 2,
      .SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD,
   };
   STEP("swapchain (flip model)");
   HRESULT hr = IDXGIFactory2_CreateSwapChainForHwnd(factory, (IUnknown *)dev, hwnd, &sd, NULL, NULL, &swap);
   if (FAILED(hr)) {
      out("flip model refused 0x%08lx, trying the blt model\n", (unsigned long)hr);
      sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
      sd.BufferCount = 1;
      TRY("swapchain (blt model)",
          IDXGIFactory2_CreateSwapChainForHwnd(factory, (IUnknown *)dev, hwnd, &sd, NULL, NULL, &swap));
   }
   out("swapchain: %s\n", sd.SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD ? "flip discard" : "blt discard");
   ID3D11Texture2D *bb;
   TRY("back buffer", IDXGISwapChain1_GetBuffer(swap, 0, &IID_ID3D11Texture2D, (void **)&bb));
   TRY("back buffer RTV", ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)bb, NULL, &bb_rtv));
   ID3D11Texture2D_Release(bb);
   return 0;
}

static int
device_ok(const char *where, HRESULT present_hr)
{
   HRESULT r = ID3D11Device_GetDeviceRemovedReason(dev);
   if (FAILED(r) || present_hr == DXGI_ERROR_DEVICE_REMOVED || present_hr == DXGI_ERROR_DEVICE_RESET ||
       present_hr == DXGI_ERROR_DEVICE_HUNG) {
      out("FAIL %s: device removed, reason 0x%08lx, Present 0x%08lx\n", where, (unsigned long)r,
          (unsigned long)present_hr);
      return 0;
   }
   return 1;
}

/* One frame: clear (color cycles with the frame) + triangle + Present. */
static HRESULT
frame(unsigned n)
{
   float c[4] = {(n % 64) / 64.0f, (n % 128) / 128.0f, 0.5f, 1.0f};
   draw_tri(bb_rtv, 256, 256, c);
   HRESULT hr = IDXGISwapChain1_Present(swap, 0, 0);
   PROGRESS();
   if ((n & 63) == 0) {
      MSG msg;
      while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE))
         DispatchMessageW(&msg);
   }
   return hr;
}

static int
run_frames(unsigned count, unsigned seconds)
{
   LARGE_INTEGER f, t0, t, last;
   unsigned n = 0, last_n = 0, occluded = 0;
   QueryPerformanceFrequency(&f);
   QueryPerformanceCounter(&t0);
   last = t0;
   STEP(seconds ? "soak" : "frames");
   for (;;) {
      HRESULT hr = frame(n);
      if (hr == DXGI_STATUS_OCCLUDED)
         occluded++;
      else if (FAILED(hr) && !device_ok("Present", hr))
         return 1;
      else if (FAILED(hr)) {
         out("FAIL Present 0x%08lx at frame %u\n", (unsigned long)hr, n);
         return 1;
      }
      n++;
      if (!device_ok("frame", S_OK))
         return 1;
      if (n % 500 == 0) {
         uint32_t px[64 * 64];
         draw_tri(rtv, 64, 64, clear_blue);
         if (readback(px) || expect(px, 32, 32, 0xff0000ff, "frame check") || expect(px, 1, 1, 0xffff0000, "frame check"))
            return 1;
      }
      QueryPerformanceCounter(&t);
      double el = (double)(t.QuadPart - t0.QuadPart) / f.QuadPart;
      if (seconds && (double)(t.QuadPart - last.QuadPart) / f.QuadPart >= 10.0) {
         out("  soak %.0f s: %u frames, %.1f fps (last 10 s)\n", el, n,
             (n - last_n) / ((double)(t.QuadPart - last.QuadPart) / f.QuadPart));
         last = t;
         last_n = n;
      }
      if ((!seconds && n >= count) || (seconds && el >= seconds)) {
         out("%s: %u frames in %.1f s, %.1f fps, %u occluded presents\n", seconds ? "soak" : "frames", n, el,
             n / el, occluded);
         return 0;
      }
   }
}

static char g_log_path[MAX_PATH];

static void
log_path_init(void)
{
   char exe[MAX_PATH];
   DWORD n = GetModuleFileNameA(NULL, exe, MAX_PATH);
   char *slash = n ? strrchr(exe, '\\') : NULL;
   if (slash) {
      slash[1] = 0;
      snprintf(g_log_path, sizeof g_log_path, "%srsid3d11draw.txt", exe);
   } else {
      snprintf(g_log_path, sizeof g_log_path, "rsid3d11draw.txt");
   }
}

static int
run_cmd(const char *cmd)
{
   STARTUPINFOA si = {.cb = sizeof si};
   PROCESS_INFORMATION pi;
   char buf[2048];
   snprintf(buf, sizeof buf, "%s", cmd);
   if (!CreateProcessA(NULL, buf, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi))
      return -1;
   WaitForSingleObject(pi.hProcess, 60000);
   DWORD code = 1;
   GetExitCodeProcess(pi.hProcess, &code);
   CloseHandle(pi.hProcess);
   CloseHandle(pi.hThread);
   return (int)code;
}

/* Session 0 has no desktop for a swapchain (0x887a0022): run the same command line in the console
 * session via a scheduled task with /IT, then relay its log. Returns the exit code to use. */
static int
relay_to_console(int argc, char **argv, unsigned budget_s)
{
   char exe[MAX_PATH], args[512] = "", cmd[2048];
   GetModuleFileNameA(NULL, exe, MAX_PATH);
   for (int i = 1; i < argc; i++) {
      strncat(args, " ", sizeof args - strlen(args) - 1);
      strncat(args, argv[i], sizeof args - strlen(args) - 1);
   }
   DeleteFileA(g_log_path);
   printf("session 0: running in the console session through schtasks /IT (up to %u s)\n", budget_s);
   fflush(stdout);
   snprintf(cmd, sizeof cmd,
            "schtasks /Create /F /TN rsid3d11draw /SC ONCE /ST 23:59 /IT /RL HIGHEST /TR \"\\\"%s\\\"%s --child\"",
            exe, args);
   if (run_cmd(cmd) != 0 || run_cmd("schtasks /Run /TN rsid3d11draw") != 0) {
      printf("FAIL schtasks could not create or start the task (is this user logged on at the console?)\n"
             "rsid3d11draw: FAIL\n");
      run_cmd("schtasks /Delete /F /TN rsid3d11draw");
      return 1;
   }
   int result = 2; /* no verdict */
   ULONGLONG end = GetTickCount64() + (ULONGLONG)budget_s * 1000;
   while (GetTickCount64() < end) {
      Sleep(1000);
      FILE *f = fopen(g_log_path, "r");
      if (!f)
         continue;
      char line[512];
      while (fgets(line, sizeof line, f))
         if (!strncmp(line, "rsid3d11draw: ", 14))
            result = strstr(line, "PASS") ? 0 : 1;
      fclose(f);
      if (result != 2)
         break;
   }
   FILE *f = fopen(g_log_path, "r");
   if (f) {
      char line[512];
      while (fgets(line, sizeof line, f))
         fputs(line, stdout);
      fclose(f);
   }
   if (result == 2)
      printf("FAIL no verdict from the console run within %u s\nrsid3d11draw: FAIL\n", budget_s);
   run_cmd("schtasks /Delete /F /TN rsid3d11draw");
   return result == 0 ? 0 : 1;
}

int
main(int argc, char **argv)
{
   const char *mode = argc > 1 ? argv[1] : "all";
   unsigned arg = argc > 2 && strcmp(argv[2], "--child") ? (unsigned)strtoul(argv[2], NULL, 0) : 0;
   int all = !strcmp(mode, "all"), fails = 0;
   int child = !strcmp(argv[argc - 1], "--child");

   const int producer = !strcmp(mode, "dwm-producer");
   log_path_init();
   if (producer) {
      char *dot = strrchr(g_log_path, '.');
      if (dot)
         strcpy(dot, "-producer.txt");
   }
   DWORD session = 0;
   ProcessIdToSessionId(GetCurrentProcessId(), &session);
   if (session == 0 && !child && (all || !strcmp(mode, "frames") || !strcmp(mode, "soak") || !strcmp(mode, "dwm") ||
                                     !strcmp(mode, "fullscreen") || !strcmp(mode, "screen") ||
                                     !strcmp(mode, "dwmlike"))) {
      unsigned budget = 120 + (!strcmp(mode, "soak") ? (arg ? arg : 60) : 0) + (all ? 60 : 0) +
                        (!strcmp(mode, "frames") ? (arg ? arg : 2000) / 10 : (all ? 200 : 0));
      return relay_to_console(argc, argv, budget);
   }

   vlog = fopen(g_log_path, "w");
   /* The UMD's own trace next to the log (screen: which resources became runtime surfaces). */
   if (!strcmp(mode, "screen") && !GetEnvironmentVariableA("D3D10UMD_TRACE", NULL, 0)) {
      char t[MAX_PATH];
      snprintf(t, sizeof t, "%s", g_log_path);
      char *dot = strrchr(t, '.');
      if (dot)
         strcpy(dot, "-umd.txt");
      SetEnvironmentVariableA("D3D10UMD_TRACE", t);
   }
   g_main_thread = GetCurrentThreadId();
   g_progress = GetTickCount64();
   AddVectoredExceptionHandler(1, on_exception);
   CreateThread(NULL, 0, watchdog, NULL, 0, NULL);

   want_idx = !strcmp(mode, "idx");
   if (create_device() || create_shaders() || create_target()) {
      out("rsid3d11draw: FAIL\n");
      return 1;
   }
   if (producer) {
      int r = dwm_producer();
      out("rsid3d11draw: %s\n", r ? "FAIL" : "PASS");
      return r;
   }
   if (all || !strcmp(mode, "tri"))
      fails += test_tri();
   if (want_idx) {
      /* The indexable-temp variant of the triangle. */
      ID3D11VertexShader *plain = vs_tri;
      vs_tri = vs_tri_idx;
      STEP("idx: triangle through an indexable temp");
      fails += test_tri();
      vs_tri = plain;
   }
   if (all || !strcmp(mode, "quad"))
      fails += test_quad();
   if (all || !strcmp(mode, "vb"))
      fails += test_vb();
   if (all || !strcmp(mode, "share"))
      fails += test_share();
   if (!strcmp(mode, "dwmlike"))
      fails += test_dwmlike(arg ? arg : 120);
   if (!strcmp(mode, "screen"))
      fails += test_screen();
   if (!strcmp(mode, "fullscreen"))
      fails += test_fullscreen(arg ? arg : 300);
   if (all || !strcmp(mode, "dwm"))
      fails += test_dwm(arg && !all ? arg : 600);
   if (all || !strcmp(mode, "frames") || !strcmp(mode, "soak")) {
      if (!swap && create_swapchain()) {
         out("rsid3d11draw: FAIL\n");
         return 1;
      }
      if (all || !strcmp(mode, "frames"))
         fails += run_frames(arg && !all ? arg : 2000, 0);
      if (all || !strcmp(mode, "soak"))
         fails += run_frames(0, arg && !all ? arg : 60);
   }

   STEP("teardown");
   ID3D11DeviceContext_ClearState(imm);
   ID3D11DeviceContext_Flush(imm);
   if (swap) {
      ID3D11RenderTargetView_Release(bb_rtv);
      IDXGISwapChain1_Release(swap);
   }
   ID3D11RenderTargetView_Release(rtv);
   ID3D11Texture2D_Release(staging);
   ID3D11Texture2D_Release(rt);
   ID3D11VertexShader_Release(vs_tri);
   ID3D11VertexShader_Release(vs_quad);
   ID3D11VertexShader_Release(vs_vb);
   if (vs_tri_idx)
      ID3D11VertexShader_Release(vs_tri_idx);
   ID3D11PixelShader_Release(ps_red);
   ID3D11PixelShader_Release(ps_tex);
   ID3D11DeviceContext_Release(imm);
   ID3D11Device_Release(dev);
   IDXGIAdapter1_Release(adapter);
   IDXGIFactory2_Release(factory);
   out("teardown: ok\n");
   out("rsid3d11draw: %s (%d failing parts)\n", fails ? "FAIL" : "PASS", fails);
   return fails ? 1 : 0;
}
