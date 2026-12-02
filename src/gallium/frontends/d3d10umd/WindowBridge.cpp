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

/* In a process that carries its own dxgi.dll (DXVK), the loader binds Microsoft's d3d11.dll to that one by its
 * name, and device creation then faults inside d3d11.dll. So the imports of dxgi.dll in the system d3d11.dll,
 * bound and delay-loaded, are pointed at the system dxgi.dll, loaded by its full path. Nothing is touched when
 * the process's dxgi.dll is the system's. */
void BindImports(HMODULE module, const char *of, HMODULE to)
{
   unsigned char *base = (unsigned char *)module;
   IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
   auto patch = [&](IMAGE_THUNK_DATA *names, IMAGE_THUNK_DATA *iat) {
      for (; names->u1.AddressOfData; names++, iat++) {
         FARPROC target = IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)
                             ? GetProcAddress(to, (LPCSTR)IMAGE_ORDINAL(names->u1.Ordinal))
                             : GetProcAddress(to, ((IMAGE_IMPORT_BY_NAME *)(base + names->u1.AddressOfData))->Name);
         DWORD old;
         if (target && VirtualProtect(&iat->u1.Function, sizeof(void *), PAGE_READWRITE, &old)) {
            iat->u1.Function = (ULONG_PTR)target;
            VirtualProtect(&iat->u1.Function, sizeof(void *), old, &old);
         }
      }
   };
   IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
   if (dir.VirtualAddress)
      for (IMAGE_IMPORT_DESCRIPTOR *d = (IMAGE_IMPORT_DESCRIPTOR *)(base + dir.VirtualAddress); d->Name; d++)
         if (!lstrcmpiA((const char *)(base + d->Name), of) && d->OriginalFirstThunk)
            patch((IMAGE_THUNK_DATA *)(base + d->OriginalFirstThunk), (IMAGE_THUNK_DATA *)(base + d->FirstThunk));
   dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT];
   if (dir.VirtualAddress)
      for (IMAGE_DELAYLOAD_DESCRIPTOR *d = (IMAGE_DELAYLOAD_DESCRIPTOR *)(base + dir.VirtualAddress); d->DllNameRVA; d++)
         if (!lstrcmpiA((const char *)(base + d->DllNameRVA), of))
            patch((IMAGE_THUNK_DATA *)(base + d->ImportNameTableRVA), (IMAGE_THUNK_DATA *)(base + d->ImportAddressTableRVA));
}

HRESULT Create(Bridge &b)
{
   typedef HRESULT (WINAPI *CreateDeviceFn)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL *, UINT,
                                           UINT, ID3D11Device **, D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);
   typedef HRESULT (WINAPI *CreateCompositionFn)(IDXGIDevice *, REFIID, void **);
   typedef HRESULT (WINAPI *CreateSurfaceHandleFn)(DWORD, SECURITY_ATTRIBUTES *, HANDLE *);
   /* By name at run time: the driver must not import the runtime it is loaded by. */
   /* The system's d3d11.dll by its full path: in a process that carries its own d3d11.dll (DXVK) the bare name is
    * that one, and this driver is reached only through Microsoft's runtime. */
   char system_d3d11[MAX_PATH + 16];
   UINT n = GetSystemDirectoryA(system_d3d11, MAX_PATH);
   if (!n || n >= MAX_PATH)
      return E_FAIL;
   lstrcatA(system_d3d11, "\\d3d11.dll");
   HMODULE d3d11 = LoadLibraryExA(system_d3d11, nullptr, 0);
   {
      char system_dxgi[MAX_PATH + 16];
      GetSystemDirectoryA(system_dxgi, MAX_PATH);
      lstrcatA(system_dxgi, "\\dxgi.dll");
      HMODULE dxgi = LoadLibraryExA(system_dxgi, nullptr, 0);
      if (d3d11 && dxgi && GetModuleHandleA("dxgi.dll") != dxgi)
         BindImports(d3d11, "dxgi.dll", dxgi);
   }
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

/* One composition period of DWM per interval, on the caller's thread, after a present that asked for it. */
extern "C" void WindowBridgePace(unsigned SyncInterval)
{
   typedef HRESULT (WINAPI *FlushFn)(void);
   static FlushFn flush;
   static bool looked;
   if (!looked) {
      HMODULE dwm = LoadLibraryA("dwmapi.dll");
      flush = dwm ? (FlushFn)(void *)GetProcAddress(dwm, "DwmFlush") : nullptr;
      looked = true;
   }
   for (unsigned i = 0; flush && i < SyncInterval && i < 4; i++) flush();
}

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
   /* The flip never waits and nothing on this thread waits after it: a present that spent 15 ms or more in here
    * (the swap chain's own sync interval, DwmFlush, the output's WaitForVBlank, even a Sleep) stalled the caller's
    * next frames for seconds (DXVK on RADV, 2026-12-02; where, is not known). The caller paces itself on its own
    * thread (WindowBridgePace) when it was asked for a sync interval. */
   (void)SyncInterval;
   const ULONGLONG t0 = GetTickCount64();
   hr = b->swapChain->Present(0, 0);
   const ULONGLONG ms = GetTickCount64() - t0;
   if (ms > 500) {
      static LONG said;
      if (InterlockedIncrement(&said) <= 4)
         D3D10UmdErrorPrintf("window bridge: Present(%u) took %llu ms (%08lx)\n", SyncInterval, ms, (unsigned long)hr);
   }
   ReleaseSRWLockExclusive(&g_lock);
   return hr;
}

/* The runtime is not re-entrant on a thread that is inside one of its driver calls (the application's Present is):
 * a device created there, or a Present issued there, faults inside d3d11.dll. So everything the bridge asks of the
 * runtime happens on one thread of its own.
 *
 * Two ways in. Synchronous (WindowBridgePresent): the caller waits for the bridge's Present. Asynchronous
 * (WindowBridgePresentAsync): the caller leaves the frame in the stage texture and goes on; the worker presents the
 * newest one. A D3D application's Present must take the second way: overlays hook IDXGISwapChain::Present for
 * the whole process and hold their lock while the application's Present runs, so the bridge's own Present, made
 * on the worker during it, waited for that lock for ever while the application waited for the worker (Steam's
 * gameoverlayrenderer64.dll with Muse Dash, 2026-12-02). */
namespace {
struct Request { void *window; unsigned width, height, interval; long result; };
Request g_request, g_async;
bool g_syncPending, g_asyncPending;
volatile LONG g_asyncResult;       /* the last asynchronous present's result; S_OK before the first */
HANDLE g_ask, g_answer, g_worker;
SRWLOCK g_askLock = SRWLOCK_INIT, g_queueLock = SRWLOCK_INIT;

DWORD WINAPI Worker(void *)
{
   for (;;) {
      WaitForSingleObject(g_ask, INFINITE);
      for (;;) {
         Request r;
         bool sync = false, any = false;
         AcquireSRWLockExclusive(&g_queueLock);
         if (g_syncPending) { r = g_request; g_syncPending = false; sync = any = true; }
         else if (g_asyncPending) { r = g_async; g_asyncPending = false; any = true; }
         ReleaseSRWLockExclusive(&g_queueLock);
         if (!any) break;
         const long result = PresentOnWorker(r.window, r.width, r.height, r.interval);
         if (sync) { g_request.result = result; SetEvent(g_answer); }
         else InterlockedExchange(&g_asyncResult, result);
      }
   }
}

bool EnsureWorker()
{
   static SRWLOCK lock = SRWLOCK_INIT;
   AcquireSRWLockExclusive(&lock);
   if (!g_worker) {
      g_ask = CreateEventA(nullptr, FALSE, FALSE, nullptr);
      g_answer = CreateEventA(nullptr, FALSE, FALSE, nullptr);
      if (g_ask && g_answer) g_worker = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr);
   }
   const bool ok = g_worker != nullptr;
   ReleaseSRWLockExclusive(&lock);
   return ok;
}
} // namespace

extern "C" long WindowBridgePresent(void *Window, unsigned Width, unsigned Height, unsigned SyncInterval)
{
   long result;
   if (!EnsureWorker()) return E_OUTOFMEMORY;
   AcquireSRWLockExclusive(&g_askLock);
   AcquireSRWLockExclusive(&g_queueLock);
   g_request = Request{Window, Width, Height, SyncInterval, E_FAIL};
   g_syncPending = true;
   ReleaseSRWLockExclusive(&g_queueLock);
   SetEvent(g_ask);
   WaitForSingleObject(g_answer, INFINITE);
   result = g_request.result;
   ReleaseSRWLockExclusive(&g_askLock);
   return result;
}

/* The frame is in the stage texture (DxgiFns.cpp); the worker presents it when it gets to it, the newest frame
 * replacing one it has not started. Returns the result of the last present that ran: a failure there is how the
 * caller learns to stop using the bridge. */
extern "C" long WindowBridgePresentAsync(void *Window, unsigned Width, unsigned Height)
{
   if (!EnsureWorker()) return E_OUTOFMEMORY;
   AcquireSRWLockExclusive(&g_queueLock);
   g_async = Request{Window, Width, Height, 0, 0};
   g_asyncPending = true;
   ReleaseSRWLockExclusive(&g_queueLock);
   SetEvent(g_ask);
   return InterlockedCompareExchange(&g_asyncResult, 0, 0);
}

namespace {
WindowBridgeFrame g_frame;
bool g_frameParked;
SRWLOCK g_frameLock = SRWLOCK_INIT;      /* one linear frame at a time */
} // namespace

extern "C" const struct WindowBridgeFrame *WindowBridgeParkedFrame(void)
{
   return g_frameParked ? &g_frame : nullptr;
}

extern "C" long WindowBridgePresentLinear(void *Window, unsigned long long Va, unsigned Width, unsigned Height,
                                          unsigned PitchBytes, unsigned Format, unsigned SyncInterval)
{
   if (!Va || (Va & 0xFFFull) || !Width || !Height || PitchBytes < Width * 4u || (PitchBytes & 3u) || Format > 1)
      return E_INVALIDARG;
   AcquireSRWLockExclusive(&g_frameLock);
   g_frame = WindowBridgeFrame{Va, Width, Height, PitchBytes, Format};
   g_frameParked = true;
   long result = WindowBridgePresent(Window, Width, Height, 0);
   g_frameParked = false;
   ReleaseSRWLockExclusive(&g_frameLock);
   if (result >= 0) WindowBridgePace(SyncInterval);
   return result;
}
