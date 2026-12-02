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

/* TRUE on the thread that is creating a bridge device right now: CreateDevice marks that device. */
int WindowBridgeCreatingDevice(void);

#ifdef __cplusplus
}
#endif
#endif
