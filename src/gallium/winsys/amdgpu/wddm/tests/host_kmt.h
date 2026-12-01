/*
 * Copyright © 2026 the ps4-uefi authors
 * SPDX-License-Identifier: MIT
 *
 * Linux host test stand-in for <d3dkmthk.h>: the types and fields the WDDM winsys uses, with
 * the SDK's names. Layout is not the SDK's; the Windows build checks the real one.
 */
#ifndef AMDGPU_WDDM_HOST_KMT_H
#define AMDGPU_WDDM_HOST_KMT_H

#include <stdint.h>

#define APIENTRY
typedef int32_t NTSTATUS;
typedef uint32_t UINT;
typedef uint32_t D3DKMT_HANDLE;
typedef uint64_t D3DGPU_VIRTUAL_ADDRESS;
typedef void *HANDLE;
typedef struct { uint32_t LowPart; int32_t HighPart; } LUID;
#define NT_SUCCESS(s) ((NTSTATUS)(s) >= 0)
#define STATUS_SUCCESS 0
#define D3DDDI_ALLOCATIONPRIORITY_NORMAL 0x78000000
typedef enum { KMTQAITYPE_UMDRIVERPRIVATE = 0, KMTQAITYPE_GETSEGMENTSIZE = 3 } KMTQUERYADAPTERINFOTYPE;
typedef struct { uint64_t DedicatedVideoMemorySize, DedicatedSystemMemorySize, SharedSystemMemorySize; } D3DKMT_SEGMENTSIZEINFO;
typedef enum { D3DKMT_MEMORY_SEGMENT_GROUP_LOCAL = 0, D3DKMT_MEMORY_SEGMENT_GROUP_NON_LOCAL = 1 } D3DKMT_MEMORY_SEGMENT_GROUP;

typedef struct { D3DKMT_HANDLE hAdapter; LUID AdapterLuid; UINT NumOfSources; int bPrecisePresentRegionsPreferred; } D3DKMT_ADAPTERINFO;
typedef struct { UINT NumAdapters; D3DKMT_ADAPTERINFO *pAdapters; } D3DKMT_ENUMADAPTERS2;
typedef struct { LUID AdapterLuid; D3DKMT_HANDLE hAdapter; } D3DKMT_OPENADAPTERFROMLUID;
typedef struct { D3DKMT_HANDLE hAdapter; } D3DKMT_CLOSEADAPTER;
typedef struct { D3DKMT_HANDLE hAdapter; KMTQUERYADAPTERINFOTYPE Type; void *pPrivateDriverData; UINT PrivateDriverDataSize; } D3DKMT_QUERYADAPTERINFO;
typedef struct { D3DKMT_HANDLE hAdapter; D3DKMT_HANDLE hDevice; } D3DKMT_CREATEDEVICE;
typedef struct { D3DKMT_HANDLE hDevice; } D3DKMT_DESTROYDEVICE;
typedef enum { D3DKMT_CLIENTHINT_DX11 = 3, D3DKMT_CLIENTHINT_VULKAN = 4 } D3DKMT_CLIENTHINT;
typedef struct { UINT NullRendering : 1; } D3DDDI_CREATECONTEXTFLAGS;
typedef struct { D3DKMT_HANDLE hDevice; UINT NodeOrdinal; UINT EngineAffinity; D3DDDI_CREATECONTEXTFLAGS Flags; void *pPrivateDriverData; UINT PrivateDriverDataSize; D3DKMT_CLIENTHINT ClientHint; D3DKMT_HANDLE hContext; } D3DKMT_CREATECONTEXTVIRTUAL;
typedef struct { D3DKMT_HANDLE hContext; } D3DKMT_DESTROYCONTEXT;
typedef struct { D3DKMT_HANDLE hDevice; int Priority; D3DKMT_HANDLE hPagingQueue; D3DKMT_HANDLE hSyncObject; void *FenceValueCPUVirtualAddress; UINT PhysicalAdapterIndex; } D3DKMT_CREATEPAGINGQUEUE;
typedef struct { D3DKMT_HANDLE hPagingQueue; } D3DDDI_DESTROYPAGINGQUEUE;
typedef struct { void *pSystemMem; const void *pPrivateDriverData; UINT PrivateDriverDataSize; UINT VidPnSourceId; D3DKMT_HANDLE hAllocation; UINT Priority; } D3DDDI_ALLOCATIONINFO2;
typedef struct { UINT CreateResource : 1, CreateShared : 1, NonSecure : 1; } D3DKMT_CREATEALLOCATIONFLAGS;
typedef struct { D3DKMT_HANDLE hDevice; D3DKMT_HANDLE hResource; D3DKMT_HANDLE hGlobalShare; const void *pPrivateRuntimeData; UINT PrivateRuntimeDataSize; const void *pPrivateDriverData; UINT PrivateDriverDataSize; UINT NumAllocations; D3DDDI_ALLOCATIONINFO2 *pAllocationInfo2; D3DKMT_CREATEALLOCATIONFLAGS Flags; } D3DKMT_CREATEALLOCATION;
typedef struct { D3DKMT_HANDLE hDevice; D3DKMT_HANDLE hResource; const D3DKMT_HANDLE *phAllocationList; UINT AllocationCount; } D3DKMT_DESTROYALLOCATION2;
typedef struct { D3DKMT_HANDLE hPagingQueue; D3DGPU_VIRTUAL_ADDRESS BaseAddress, MinimumAddress, MaximumAddress; } D3DDDI_RESERVEGPUVIRTUALADDRESS;
typedef struct { UINT Write : 1, Execute : 1, Zero : 1, NoAccess : 1; } D3DDDIGPUVIRTUALADDRESS_PROTECTION_TYPE;
typedef struct { D3DKMT_HANDLE hPagingQueue; D3DGPU_VIRTUAL_ADDRESS BaseAddress, MinimumAddress, MaximumAddress; D3DKMT_HANDLE hAllocation; uint64_t OffsetInPages, SizeInPages; D3DDDIGPUVIRTUALADDRESS_PROTECTION_TYPE Protection; uint64_t DriverProtection; UINT Reserved0; uint64_t Reserved1; D3DGPU_VIRTUAL_ADDRESS VirtualAddress; uint64_t PagingFenceValue; } D3DDDI_MAPGPUVIRTUALADDRESS;
typedef struct { D3DKMT_HANDLE hAdapter; D3DGPU_VIRTUAL_ADDRESS BaseAddress; uint64_t Size; } D3DKMT_FREEGPUVIRTUALADDRESS;
typedef struct { UINT CantTrimFurther : 1, MustSucceed : 1; } D3DDDI_MAKERESIDENT_FLAGS;
typedef struct { D3DKMT_HANDLE hPagingQueue; UINT NumAllocations; const D3DKMT_HANDLE *AllocationList; const UINT *PriorityList; D3DDDI_MAKERESIDENT_FLAGS Flags; uint64_t PagingFenceValue; uint64_t NumBytesToTrim; } D3DDDI_MAKERESIDENT;
typedef struct { UINT EvictOnlyIfNecessary : 1; } D3DDDI_EVICT_FLAGS;
typedef struct { D3DKMT_HANDLE hDevice; UINT NumAllocations; const D3DKMT_HANDLE *AllocationList; D3DDDI_EVICT_FLAGS Flags; uint64_t NumBytesToTrim; } D3DKMT_EVICT;
typedef struct { D3DKMT_HANDLE hDevice; D3DKMT_HANDLE hAllocation; UINT Flags; void *pData; } D3DKMT_LOCK2;
typedef struct { D3DKMT_HANDLE hDevice; D3DKMT_HANDLE hAllocation; } D3DKMT_UNLOCK2;
typedef struct { D3DGPU_VIRTUAL_ADDRESS Commands; UINT CommandLength; UINT Flags; uint64_t PresentHistoryToken; UINT BroadcastContextCount; D3DKMT_HANDLE BroadcastContext[64]; void *pPrivateDriverData; UINT PrivateDriverDataSize; } D3DKMT_SUBMITCOMMAND;
#define D3DDDI_MONITORED_FENCE 5
typedef struct { uint64_t InitialFenceValue; void *FenceValueCPUVirtualAddress; D3DGPU_VIRTUAL_ADDRESS FenceValueGPUVirtualAddress; UINT EngineAffinity; } D3DDDI_MONITORED_FENCE_INFO;
typedef struct { int Type; UINT Flags; D3DDDI_MONITORED_FENCE_INFO MonitoredFence; } D3DDDI_SYNCHRONIZATIONOBJECTINFO2;
typedef struct { D3DKMT_HANDLE hDevice; D3DDDI_SYNCHRONIZATIONOBJECTINFO2 Info; D3DKMT_HANDLE hSyncObject; } D3DKMT_CREATESYNCHRONIZATIONOBJECT2;
typedef struct { UINT ObjectCount; const D3DKMT_HANDLE *ObjectHandleArray; UINT Flags; UINT BroadcastContextCount; const D3DKMT_HANDLE *BroadcastContextArray; union { uint64_t FenceValue; const uint64_t *MonitoredFenceValueArray; }; } D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMGPU2;
typedef struct { D3DKMT_HANDLE hSyncObject; } D3DKMT_DESTROYSYNCHRONIZATIONOBJECT;
typedef struct { D3DKMT_HANDLE hDevice; UINT ObjectCount; const D3DKMT_HANDLE *ObjectHandleArray; const uint64_t *FenceValueArray; HANDLE hAsyncEvent; UINT Flags; } D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMCPU;
typedef struct { void *hProcess; D3DKMT_HANDLE hAdapter; D3DKMT_MEMORY_SEGMENT_GROUP MemorySegmentGroup; uint64_t Budget, CurrentUsage, CurrentReservation, AvailableForReservation; UINT PhysicalAdapterIndex; } D3DKMT_QUERYVIDEOMEMORYINFO;

#endif
