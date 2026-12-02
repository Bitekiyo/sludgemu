#include "hle/d3d12/placed_targets.h"

#include "gpu/console_layout.h"
#include "gpu/formats.h"

// Mips of a description: 0 names the full chain.
static u32 mip_count(const D3D12_RESOURCE_DESC1& d) {
    if (d.MipLevels)
        return d.MipLevels;
    u64 largest = d.Width > d.Height ? d.Width : d.Height;
    if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D && d.DepthOrArraySize > largest)
        largest = d.DepthOrArraySize;
    u32 mips = 1;
    while (largest > 1) {
        largest >>= 1;
        mips++;
    }
    return mips;
}

// Whether two descriptions put the same elements at the same places, for the slices both have: console
// layouts put the smallest mips first, so mip offsets depend on the mip count; a slice holds a whole mip
// chain, so a view of fewer array slices sees the first ones (volumes lay out depth inside each mip).
static bool same_shape(const D3D12_RESOURCE_DESC1& written, u32 written_swizzle, const D3D12_RESOURCE_DESC1& view,
                       u32 view_swizzle) {
    if (written.Dimension != view.Dimension || written.Width != view.Width || written.Height != view.Height ||
        written.SampleDesc.Count != view.SampleDesc.Count || written.SampleDesc.Quality != view.SampleDesc.Quality ||
        mip_count(written) != mip_count(view) || written_swizzle != view_swizzle)
        return false;
    if (written.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? view.DepthOrArraySize != written.DepthOrArraySize
                                                                 : view.DepthOrArraySize > written.DepthOrArraySize)
        return false;
    FormatInfo a = format_info(written.Format), b = format_info(view.Format);
    return a.kind != FORMAT_KIND_UNKNOWN && a.bytes_per_element == b.bytes_per_element &&
           a.block_width == b.block_width && a.block_height == b.block_height;
}

PlacedTargetMatch placed_target_match(const D3D12_RESOURCE_DESC1& written, u32 written_swizzle,
                                      const D3D12_RESOURCE_DESC1& view, u32 view_swizzle,
                                      DXGI_FORMAT view_format) {
    if (!same_shape(written, written_swizzle, view, view_swizzle))
        return PLACED_TARGET_OTHER_SHAPE;
    if (written.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)
        return PLACED_TARGET_UNREADABLE;
    if (view_format == DXGI_FORMAT_UNKNOWN)
        view_format = view.Format;
    if (format_info(view_format).kind == FORMAT_KIND_STENCIL)
        return PLACED_TARGET_STENCIL;
    if (!format_viewable_uncast(written.Format, written.Flags, view_format))
        return PLACED_TARGET_OTHER_FORMAT;
    return PLACED_TARGET_SAME;
}

u32 placed_target_swizzle(const D3D12_RESOURCE_DESC1& desc) {
    ConsoleTextureDesc t = {};
    t.dimension = desc.Dimension;
    t.width = desc.Width;
    t.height = desc.Height;
    t.depth_or_array_size = desc.DepthOrArraySize;
    t.mip_levels = desc.MipLevels;
    t.format = desc.Format;
    t.sample_count = desc.SampleDesc.Count;
    t.layout = desc.Layout;
    t.flags = desc.Flags;
    u32 rotation = desc.Layout == D3D12_TEXTURE_LAYOUT_ROW_MAJOR ? 0 : (u32)desc.Layout & 0xF000u;
    return console_swizzle_mode(t) | rotation;
}
