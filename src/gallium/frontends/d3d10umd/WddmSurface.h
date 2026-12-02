/*
 * Copyright © 2026 the ps4-uefi authors
 * SPDX-License-Identifier: MIT
 *
 * Runtime-owned surfaces and pfnPresentCb for hardware screens (WddmSurface.cpp).
 */
#pragma once

#include "DriverIncludes.h"
#include "util/format/u_formats.h"

struct Device;
struct Resource;
struct pipe_resource;

bool WddmSurfacesEnabled(Device *device);
bool WddmSurfaceFormatSupported(enum pipe_format f);
HRESULT WddmCreateSurface(Device *device, Resource *res, const struct pipe_resource *templ, bool primary,
                          bool shared, UINT vidpn);
HRESULT WddmOpenSurface(Device *device, Resource *res, const D3D10DDIARG_OPENRESOURCE *open);
void WddmReleaseSurface(Device *device, Resource *res);
HRESULT WddmPresent(Device *device, Resource *src, Resource *dst, void *dxgi_context, UINT flags);
