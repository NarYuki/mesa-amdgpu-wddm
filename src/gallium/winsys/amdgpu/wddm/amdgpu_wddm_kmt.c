/*
 * Copyright © 2026 the ps4-uefi authors
 * SPDX-License-Identifier: MIT
 */
#include "amdgpu_wddm_kmt.h"

#include <stdio.h>

bool
amdgpu_wddm_kmt_load(struct amdgpu_wddm_kmt *kmt)
{
   HMODULE gdi = GetModuleHandleA("gdi32.dll");
   if (!gdi)
      gdi = LoadLibraryA("gdi32.dll");
   if (!gdi)
      return false;

#define X(name, arg)                                                                 \
   kmt->name = (NTSTATUS(APIENTRY *)(arg))(void *)GetProcAddress(gdi, "D3DKMT" #name); \
   if (!kmt->name) {                                                                 \
      fprintf(stderr, "amdgpu-wddm: gdi32 has no D3DKMT" #name "\n");                \
      return false;                                                                  \
   }
   AMDGPU_WDDM_KMT_FUNCS(X)
#undef X
   return true;
}
