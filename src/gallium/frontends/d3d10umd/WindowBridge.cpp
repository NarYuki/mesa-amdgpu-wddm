/* See WindowBridge.h. Only Windows SDK headers here: the DDK's D3D10 DDI headers and d3d11.h do not mix. */
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_3.h>
#include <dcomp.h>

#include "WindowBridge.h"

extern "C" void D3D10UmdErrorPrintf(const char *format, ...);

namespace {

struct Bridge {
   HWND window;
   unsigned width, height;
   LONG clientWidth, clientHeight;
   ID3D11Device *device;
   ID3D11DeviceContext *context;
   IDXGISwapChain1 *swapChain;
   IDCompositionDevice *composition;
   IDCompositionTarget *target;
   IDCompositionVisual *visual;
   IUnknown *surface;
   HANDLE surfaceHandle;
   bool failed;
};

Bridge g_bridges[8];
SRWLOCK g_lock = SRWLOCK_INIT;
thread_local int t_creating;

template <typename T> void Release(T *&p) { if (p) { p->Release(); p = nullptr; } }

void Destroy(Bridge &b)
{
   Release(b.visual);
   Release(b.surface);
   if (b.surfaceHandle) { CloseHandle(b.surfaceHandle); b.surfaceHandle = nullptr; }
   Release(b.target);
   Release(b.composition);
   Release(b.swapChain);
   Release(b.context);
   Release(b.device);
}

HRESULT Create(Bridge &b)
{
   typedef HRESULT (WINAPI *CreateDeviceFn)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL *, UINT,
                                           UINT, ID3D11Device **, D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);
   typedef HRESULT (WINAPI *CreateCompositionFn)(IDXGIDevice *, REFIID, void **);
   typedef HRESULT (WINAPI *CreateSurfaceHandleFn)(DWORD, SECURITY_ATTRIBUTES *, HANDLE *);
   /* By name at run time: the driver must not import the runtime it is loaded by. */
   HMODULE d3d11 = GetModuleHandleA("d3d11.dll");
   HMODULE dcomp = LoadLibraryA("dcomp.dll");
   CreateDeviceFn createDevice = d3d11 ? (CreateDeviceFn)(void *)GetProcAddress(d3d11, "D3D11CreateDevice") : nullptr;
   CreateCompositionFn createComposition =
      dcomp ? (CreateCompositionFn)(void *)GetProcAddress(dcomp, "DCompositionCreateDevice") : nullptr;
   CreateSurfaceHandleFn createSurfaceHandle =
      dcomp ? (CreateSurfaceHandleFn)(void *)GetProcAddress(dcomp, "DCompositionCreateSurfaceHandle") : nullptr;
   if (!createDevice || !createComposition || !createSurfaceHandle)
      return E_NOINTERFACE;

   static const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_10_0};
   D3D_FEATURE_LEVEL got;
   t_creating = 1;
   HRESULT hr = createDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 1,
                             D3D11_SDK_VERSION, &b.device, &got, &b.context);
   t_creating = 0;
   if (FAILED(hr))
      return hr;

   IDXGIDevice *dxgiDevice = nullptr;
   IDXGIAdapter *adapter = nullptr;
   IDXGIFactory2 *factory = nullptr;
   hr = b.device->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgiDevice);
   if (SUCCEEDED(hr)) hr = dxgiDevice->GetAdapter(&adapter);
   if (SUCCEEDED(hr)) hr = adapter->GetParent(__uuidof(IDXGIFactory2), (void **)&factory);
   if (SUCCEEDED(hr)) {
      DXGI_SWAP_CHAIN_DESC1 d = {};
      d.Width = b.width;
      d.Height = b.height;
      d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
      d.SampleDesc.Count = 1;
      d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
      d.BufferCount = 2;
      d.Scaling = DXGI_SCALING_STRETCH;
      d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
      d.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
      /* The swap chain of a composition surface handle, as XAML and the browsers make theirs: DXGI presents those
       * as redirected flips with a token. A plain CreateSwapChainForComposition chain is presented as a Blt on
       * this system (as an HWND chain is), which dxgkrnl refuses. */
      IDXGIFactoryMedia *media = nullptr;
      hr = createSurfaceHandle(0x0003 /* COMPOSITIONOBJECT_ALL_ACCESS */, nullptr, &b.surfaceHandle);
      if (SUCCEEDED(hr)) hr = factory->QueryInterface(__uuidof(IDXGIFactoryMedia), (void **)&media);
      if (SUCCEEDED(hr))
         hr = media->CreateSwapChainForCompositionSurfaceHandle(b.device, b.surfaceHandle, &d, nullptr, &b.swapChain);
      Release(media);
   }
   if (SUCCEEDED(hr)) hr = createComposition(dxgiDevice, __uuidof(IDCompositionDevice), (void **)&b.composition);
   if (SUCCEEDED(hr)) hr = b.composition->CreateSurfaceFromHandle(b.surfaceHandle, &b.surface);
   /* topmost: over the window's own (GDI) content, which nothing draws any more */
   if (SUCCEEDED(hr)) hr = b.composition->CreateTargetForHwnd(b.window, TRUE, &b.target);
   if (SUCCEEDED(hr)) hr = b.composition->CreateVisual(&b.visual);
   if (SUCCEEDED(hr)) hr = b.visual->SetContent(b.surface);
   if (SUCCEEDED(hr)) hr = b.target->SetRoot(b.visual);
   if (SUCCEEDED(hr)) hr = b.composition->Commit();
   Release(factory);
   Release(adapter);
   Release(dxgiDevice);
   b.clientWidth = (LONG)b.width;
   b.clientHeight = (LONG)b.height;
   return hr;
}

} // namespace

extern "C" int WindowBridgeCreatingDevice(void)
{
   return t_creating;
}

static long PresentOnWorker(void *Window, unsigned Width, unsigned Height, unsigned SyncInterval)
{
   HWND window = (HWND)Window;
   HRESULT hr = S_OK;
   Bridge *b = nullptr, *spare = nullptr;

   if (!window || !Width || !Height)
      return E_INVALIDARG;
   AcquireSRWLockExclusive(&g_lock);
   for (Bridge &c : g_bridges) {
      if (c.window && !IsWindow(c.window)) {       /* its window is gone */
         Destroy(c);
         c = Bridge();
      }
      if (c.window == window) b = &c;
      else if (!c.window && !spare) spare = &c;
   }
   if (!b) {
      if (!spare) { ReleaseSRWLockExclusive(&g_lock); return E_OUTOFMEMORY; }
      b = spare;
      b->window = window;
      b->width = Width;
      b->height = Height;
      hr = Create(*b);
      if (FAILED(hr)) {
         Destroy(*b);
         b->failed = true;
         D3D10UmdErrorPrintf("window bridge: no composition swap chain for window %p (%ux%u): %08lx\n", Window, Width,
                             Height, (unsigned long)hr);
      }
   }
   if (b->failed) { ReleaseSRWLockExclusive(&g_lock); return E_FAIL; }

   if (b->width != Width || b->height != Height) {
      hr = b->swapChain->ResizeBuffers(2, Width, Height, DXGI_FORMAT_B8G8R8A8_UNORM, 0);
      if (FAILED(hr)) {
         D3D10UmdErrorPrintf("window bridge: ResizeBuffers %ux%u: %08lx\n", Width, Height, (unsigned long)hr);
         Destroy(*b);
         b->failed = true;
         ReleaseSRWLockExclusive(&g_lock);
         return hr;
      }
      b->width = Width;
      b->height = Height;
      b->clientWidth = b->clientHeight = 0;         /* the transform below is set again */
   }
   /* The swap chain has the back buffer's size; the window's client area may not (DXGI stretches such presents). */
   RECT rc;
   if (GetClientRect(window, &rc) && rc.right > 0 && rc.bottom > 0 &&
       (rc.right != b->clientWidth || rc.bottom != b->clientHeight)) {
      D2D_MATRIX_3X2_F m = {(float)rc.right / (float)Width, 0, 0, (float)rc.bottom / (float)Height, 0, 0};
      b->visual->SetTransform(m);
      b->composition->Commit();
      b->clientWidth = rc.right;
      b->clientHeight = rc.bottom;
   }
   /* Re-enters this driver on the bridge device: its Present blits the parked source into the back buffer first. */
   hr = b->swapChain->Present(SyncInterval > 4 ? 4 : SyncInterval, 0);
   ReleaseSRWLockExclusive(&g_lock);
   return hr;
}

/* The runtime is not re-entrant on a thread that is inside one of its driver calls (the application's Present is):
 * a device created there, or a Present issued there, faults inside d3d11.dll. So everything the bridge asks of the
 * runtime happens on one thread of its own, and the presenting thread waits for it. */
namespace {
struct Request { void *window; unsigned width, height, interval; long result; };
Request g_request;
HANDLE g_ask, g_answer, g_worker;
SRWLOCK g_askLock = SRWLOCK_INIT;

DWORD WINAPI Worker(void *)
{
   for (;;) {
      WaitForSingleObject(g_ask, INFINITE);
      g_request.result = PresentOnWorker(g_request.window, g_request.width, g_request.height, g_request.interval);
      SetEvent(g_answer);
   }
}
} // namespace

extern "C" long WindowBridgePresent(void *Window, unsigned Width, unsigned Height, unsigned SyncInterval)
{
   long result;
   AcquireSRWLockExclusive(&g_askLock);
   if (!g_worker) {
      g_ask = CreateEventA(nullptr, FALSE, FALSE, nullptr);
      g_answer = CreateEventA(nullptr, FALSE, FALSE, nullptr);
      if (g_ask && g_answer) g_worker = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr);
   }
   if (!g_worker) { ReleaseSRWLockExclusive(&g_askLock); return E_OUTOFMEMORY; }
   g_request = Request{Window, Width, Height, SyncInterval, E_FAIL};
   SetEvent(g_ask);
   WaitForSingleObject(g_answer, INFINITE);
   result = g_request.result;
   ReleaseSRWLockExclusive(&g_askLock);
   return result;
}
