#pragma once

#include <windows.h>
#include <d3d12.h>

#include "common/types.h"

// Views of placed memory over render target, depth and UAV textures.
//
// Titles also read the memory of a texture the GPU renders to through views that name only an address and
// a description (views of placed memory). The texture's contents exist only in its desktop texture, so
// such a view must show that texture, not a texture of its own filled from the title memory (which never
// sees what the GPU wrote). It can where the view describes the same texture: the same place, the same
// layout of elements in memory, and a format desktop lets a shader read the texture as. Anything else
// keeps a texture of its own.

enum PlacedTargetMatch : u8 {
    PLACED_TARGET_SAME,         // the view shows the texture: view it
    PLACED_TARGET_OTHER_SHAPE,  // another dimension, size, mip count, sample count, element size or swizzle
    PLACED_TARGET_OTHER_FORMAT, // the same memory layout, but desktop can't show the texture in the view's
                                // format without castable formats (or a copy, for depth read as colour)
    PLACED_TARGET_STENCIL,      // a view of a stencil format (its plane is elsewhere on console)
    PLACED_TARGET_UNREADABLE,   // the texture denies shader reads
};

// How a view at a written texture's address relates to it. `written` and `view` are the console
// descriptions, `written_swizzle` and `view_swizzle` their swizzle modes as laid out in memory (with the
// bank rotation; see placed_target_swizzle), `view_format` the console format the view reads in.
PlacedTargetMatch placed_target_match(const D3D12_RESOURCE_DESC1& written, u32 written_swizzle,
                                      const D3D12_RESOURCE_DESC1& view, u32 view_swizzle,
                                      DXGI_FORMAT view_format);

// The swizzle value placed_target_match compares: the swizzle mode (console_swizzle_mode) and the bank
// rotation the description's layout names.
u32 placed_target_swizzle(const D3D12_RESOURCE_DESC1& desc);
