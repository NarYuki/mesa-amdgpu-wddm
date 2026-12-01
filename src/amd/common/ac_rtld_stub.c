/*
 * Copyright © 2026 the ps4-uefi authors
 * SPDX-License-Identifier: MIT
 *
 * ac_rtld without libelf (radeonsi on Windows/WDDM). ACO emits raw binaries, so the ELF
 * linker is only reached for LLVM shaders, which that build does not have.
 */
#include "ac_rtld.h"

#include <string.h>

bool
ac_rtld_open(struct ac_rtld_binary *binary, struct ac_rtld_open_info i)
{
   memset(binary, 0, sizeof(*binary));
   return false;
}

void
ac_rtld_close(struct ac_rtld_binary *binary)
{
}

bool
ac_rtld_get_section_by_name(struct ac_rtld_binary *binary, const char *name, const char **data,
                            size_t *nbytes)
{
   return false;
}

bool
ac_rtld_read_config(const struct ac_compiler_info *compiler_info, struct ac_rtld_binary *binary,
                    struct ac_shader_config *config)
{
   return false;
}

int
ac_rtld_upload(struct ac_rtld_upload_info *u)
{
   return -1;
}
