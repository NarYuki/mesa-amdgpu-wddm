/*
 * Presents to a window (classic HWND swap chains) on the GPU. MIT, the ps4-uefi authors, 2026.
 *
 * dxgkrnl refuses a D3DKMTPresent that names a window while DWM owns the source, and the window's own redirection
 * surface is system memory. What DWM does take from this adapter without a CPU copy is a composition swap chain
 * (a redirected flip with a present token). So each presented window gets one, on a second D3D11 device of this
 * driver in the same process, shown over the window's client area by a DirectComposition target. A frame is one
 * GPU blit from the application's back buffer into that swap chain's back buffer and its Present. This is what
 * Mesa's own Vulkan WSI does on Windows (wsi_common_win32.cpp, the DXGI path).
 */
#ifndef WINDOW_BRIDGE_H
#define WINDOW_BRIDGE_H

#ifdef __cplusplus
extern "C" {
#endif

/* Present the frame the caller parked (WindowBridgeSource in DxgiFns.cpp) to Window, Width x Height pixels.
 * 0 on success; anything else: the caller presents some other way. Window is a HWND. */
long WindowBridgePresent(void *Window, unsigned Width, unsigned Height, unsigned SyncInterval);

/* A frame that is not a resource of this driver but a linear 32 bit surface at a GPU virtual address of this
 * process (the address space is the process's, whichever driver mapped the surface): what the Vulkan driver's WSI
 * presents. Exported from the driver DLL under this name. Format: 0 B8G8R8A8, 1 R8G8B8A8. The caller has
 * finished rendering into it. 0 on success. */
struct WindowBridgeFrame {
   unsigned long long va;
   unsigned width, height, pitch, format;
};
__declspec(dllexport) long WindowBridgePresentLinear(void *Window, unsigned long long Va, unsigned Width,
                                                     unsigned Height, unsigned PitchBytes, unsigned Format,
                                                     unsigned SyncInterval);
/* The frame parked by WindowBridgePresentLinear for the bridge device's Present, or NULL. */
const struct WindowBridgeFrame *WindowBridgeParkedFrame(void);

/* As WindowBridgePresent, without waiting: the frame is the stage texture the caller filled. The result is the
 * last finished present's. */
long WindowBridgePresentAsync(void *Window, unsigned Width, unsigned Height);

/* The pacing of a present with a sync interval: called by the presenting thread after WindowBridgePresent. */
void WindowBridgePace(unsigned SyncInterval);

/* TRUE on the thread that is creating a bridge device right now: CreateDevice marks that device. */
__declspec(dllexport) int WindowBridgeCreatingDevice(void);

#ifdef __cplusplus
}
#endif
#endif
