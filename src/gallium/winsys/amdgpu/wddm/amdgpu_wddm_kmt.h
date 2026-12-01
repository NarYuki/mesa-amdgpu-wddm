/*
 * Copyright © 2026 the ps4-uefi authors
 * SPDX-License-Identifier: MIT
 *
 * D3DKMT thunks resolved from gdi32.dll at run time. The d3d10umd frontend links stub
 * D3DKMT* symbols of its own (frontends/d3d10umd/D3DKMT.cpp), so calling the import
 * directly would hit those stubs; GetProcAddress avoids the clash.
 */
#ifndef AMDGPU_WDDM_KMT_H
#define AMDGPU_WDDM_KMT_H

#include <stdbool.h>
#ifdef AMDGPU_WDDM_HOST_TEST
/* Linux host test: only the fields the winsys touches (tests/host_kmt.h), no Windows SDK. */
#include "host_kmt.h"
#else
#include <windows.h>
#include <winternl.h>
#include <d3dkmthk.h>
#endif

#define AMDGPU_WDDM_KMT_FUNCS(X)                                     \
   X(EnumAdapters2, D3DKMT_ENUMADAPTERS2 *)                          \
   X(OpenAdapterFromLuid, D3DKMT_OPENADAPTERFROMLUID *)              \
   X(CloseAdapter, const D3DKMT_CLOSEADAPTER *)                      \
   X(QueryAdapterInfo, const D3DKMT_QUERYADAPTERINFO *)              \
   X(CreateDevice, D3DKMT_CREATEDEVICE *)                            \
   X(DestroyDevice, const D3DKMT_DESTROYDEVICE *)                    \
   X(CreateContextVirtual, D3DKMT_CREATECONTEXTVIRTUAL *)            \
   X(DestroyContext, const D3DKMT_DESTROYCONTEXT *)                  \
   X(CreatePagingQueue, D3DKMT_CREATEPAGINGQUEUE *)                  \
   X(DestroyPagingQueue, D3DDDI_DESTROYPAGINGQUEUE *)                \
   X(CreateAllocation2, D3DKMT_CREATEALLOCATION *)                   \
   X(DestroyAllocation2, const D3DKMT_DESTROYALLOCATION2 *)          \
   X(ReserveGpuVirtualAddress, D3DDDI_RESERVEGPUVIRTUALADDRESS *)    \
   X(MapGpuVirtualAddress, D3DDDI_MAPGPUVIRTUALADDRESS *)            \
   X(FreeGpuVirtualAddress, const D3DKMT_FREEGPUVIRTUALADDRESS *)    \
   X(MakeResident, D3DDDI_MAKERESIDENT *)                            \
   X(Evict, D3DKMT_EVICT *)                                          \
   X(Lock2, D3DKMT_LOCK2 *)                                          \
   X(Unlock2, const D3DKMT_UNLOCK2 *)                                \
   X(SubmitCommand, const D3DKMT_SUBMITCOMMAND *)                    \
   X(CreateSynchronizationObject2, D3DKMT_CREATESYNCHRONIZATIONOBJECT2 *) \
   X(DestroySynchronizationObject, const D3DKMT_DESTROYSYNCHRONIZATIONOBJECT *) \
   X(SignalSynchronizationObjectFromGpu2, const D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMGPU2 *) \
   X(WaitForSynchronizationObjectFromCpu, const D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMCPU *) \
   X(QueryVideoMemoryInfo, D3DKMT_QUERYVIDEOMEMORYINFO *)

struct amdgpu_wddm_kmt {
#define X(name, arg) NTSTATUS(APIENTRY *name)(arg);
   AMDGPU_WDDM_KMT_FUNCS(X)
#undef X
};

/* Resolves every thunk once; false if gdi32 lacks one (pre-WDDM2 Windows). */
bool amdgpu_wddm_kmt_load(struct amdgpu_wddm_kmt *kmt);

#endif
