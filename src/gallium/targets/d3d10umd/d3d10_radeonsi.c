/*
 * Copyright © 2026 the ps4-uefi authors
 * SPDX-License-Identifier: MIT
 *
 * d3d10umd target on radeonsi + the WDDM winsys (bc250d3d_radeonsi.dll).
 */
#include <windows.h>

#include "pipe/p_screen.h"
#include "util/u_debug.h"
#include "amdgpu/wddm/amdgpu_wddm_public.h"

/* D3DDDICB_QUERYADAPTERINFO (d3dumddi.h), declared here to keep the DDK headers out of C. */
struct qai {
   void *pPrivateDriverData;
   UINT PrivateDriverDataSize;
};
typedef HRESULT(APIENTRY *query_cb)(HANDLE, const struct qai *);

struct runtime_adapter {
   HANDLE rt_adapter;
   query_cb query;
};

static int32_t
query_umd_private(void *cookie, void *data, uint32_t size)
{
   struct runtime_adapter *ra = cookie;
   struct qai q = {data, size};
   return ra->query ? (int32_t)ra->query(ra->rt_adapter, &q) : -1;
}

struct pipe_screen *
d3d10_create_hw_screen(HANDLE hRTAdapter, void *query)
{
   /* Only used during screen creation (the caps read), so a stack cookie is enough. */
   struct runtime_adapter ra = {hRTAdapter, (query_cb)query};
   struct amdgpu_wddm_adapter adapter = {
      .luid = 0,
      .cookie = &ra,
      .query_umd_private = query_umd_private,
   };
   struct pipe_screen_config config = {0};

   return radeonsi_screen_create_wddm(&adapter, &config);
}
