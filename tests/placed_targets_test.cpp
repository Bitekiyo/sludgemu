// Tests for views of placed memory over render target textures (hle/d3d12/placed_targets) and the format
// casting rules they use (gpu/formats).

#include "gpu/console_layout.h"
#include "gpu/formats.h"
#include "hle/d3d12/placed_targets.h"
#include "test.h"

static D3D12_RESOURCE_DESC1 texture_2d(u64 width, u32 height, u16 slices, u16 mips, DXGI_FORMAT format,
                                       D3D12_RESOURCE_FLAGS flags) {
    D3D12_RESOURCE_DESC1 d = {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = width;
    d.Height = height;
    d.DepthOrArraySize = slices;
    d.MipLevels = mips;
    d.Format = format;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    d.Flags = flags;
    return d;
}

// The view as titles describe it: the target's description without the write flags, in the swizzle
// mode the target was laid out in.
static D3D12_RESOURCE_DESC1 view_of(const D3D12_RESOURCE_DESC1& written) {
    D3D12_RESOURCE_DESC1 v = written;
    v.Flags = D3D12_RESOURCE_FLAG_NONE;
    v.Layout = (D3D12_TEXTURE_LAYOUT)(CONSOLE_LAYOUT_SWIZZLE | (placed_target_swizzle(written) & 0x1F));
    return v;
}

static PlacedTargetMatch match(const D3D12_RESOURCE_DESC1& written, const D3D12_RESOURCE_DESC1& view,
                               DXGI_FORMAT view_format) {
    return placed_target_match(written, placed_target_swizzle(written), view, placed_target_swizzle(view),
                               view_format);
}

static void test_cast_families() {
    CHECK(format_cast_family(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) == DXGI_FORMAT_R8G8B8A8_TYPELESS);
    CHECK(format_cast_family(DXGI_FORMAT_D32_FLOAT) == DXGI_FORMAT_R32_TYPELESS);
    CHECK(format_cast_family(DXGI_FORMAT_R32_UINT) == DXGI_FORMAT_R32_TYPELESS);
    CHECK(format_cast_family(DXGI_FORMAT_X24_TYPELESS_G8_UINT) == DXGI_FORMAT_R24G8_TYPELESS);
    CHECK(format_cast_family(DXGI_FORMAT_R16_TYPELESS) == DXGI_FORMAT_R16_TYPELESS);
    CHECK(format_cast_family(DXGI_FORMAT_R11G11B10_FLOAT) == DXGI_FORMAT_R11G11B10_FLOAT);
    CHECK(format_cast_family(DXGI_FORMAT_BC7_UNORM_SRGB) == DXGI_FORMAT_BC7_TYPELESS);

    const u32 rt = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    const u32 ds = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    // Fully typed textures: their own format only.
    CHECK(format_viewable_uncast(DXGI_FORMAT_R8G8B8A8_UNORM, rt, DXGI_FORMAT_UNKNOWN));
    CHECK(format_viewable_uncast(DXGI_FORMAT_R8G8B8A8_UNORM, rt, DXGI_FORMAT_R8G8B8A8_UNORM));
    CHECK(!format_viewable_uncast(DXGI_FORMAT_R8G8B8A8_UNORM, rt, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB));
    CHECK(!format_viewable_uncast(DXGI_FORMAT_R11G11B10_FLOAT, rt, DXGI_FORMAT_R32_UINT));
    // Typeless ones (depth textures are created typeless): their family.
    CHECK(format_viewable_uncast(DXGI_FORMAT_R8G8B8A8_TYPELESS, rt, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB));
    CHECK(format_viewable_uncast(DXGI_FORMAT_D32_FLOAT, ds, DXGI_FORMAT_D32_FLOAT));
    CHECK(format_viewable_uncast(DXGI_FORMAT_D32_FLOAT, ds, DXGI_FORMAT_R32_FLOAT));
    CHECK(format_viewable_uncast(DXGI_FORMAT_D32_FLOAT, ds, DXGI_FORMAT_R32_UINT));
    CHECK(!format_viewable_uncast(DXGI_FORMAT_D32_FLOAT, ds, DXGI_FORMAT_R16G16_UNORM));
    CHECK(format_viewable_uncast(DXGI_FORMAT_D24_UNORM_S8_UINT, ds, DXGI_FORMAT_R24_UNORM_X8_TYPELESS));
    CHECK(!format_viewable_uncast(DXGI_FORMAT_D16_UNORM, ds, DXGI_FORMAT_R16G16_UNORM));
    // Stand-ins: their own family only.
    CHECK(format_viewable_uncast(CONSOLE_FORMAT_D16_UNORM_S8_UINT, ds, CONSOLE_FORMAT_R16_UNORM_X8_TYPELESS));
    CHECK(!format_viewable_uncast(CONSOLE_FORMAT_D16_UNORM_S8_UINT, ds, DXGI_FORMAT_R16_UNORM));
    CHECK(format_viewable_uncast(CONSOLE_FORMAT_R10G10B10_7E3_A2_FLOAT, rt, CONSOLE_FORMAT_R10G10B10_7E3_A2_FLOAT));
    CHECK(!format_viewable_uncast(CONSOLE_FORMAT_R10G10B10_7E3_A2_FLOAT, rt, DXGI_FORMAT_R10G10B10A2_UNORM));
    CHECK(format_viewable_uncast(DXGI_FORMAT_R9G9B9E5_SHAREDEXP, rt, DXGI_FORMAT_R9G9B9E5_SHAREDEXP));
}

static void test_colour_targets() {
    const D3D12_RESOURCE_FLAGS rt = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_RESOURCE_DESC1 w = texture_2d(1920, 1080, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, rt);
    D3D12_RESOURCE_DESC1 v = view_of(w);
    CHECK(match(w, v, DXGI_FORMAT_R8G8B8A8_UNORM) == PLACED_TARGET_SAME);
    CHECK(match(w, v, DXGI_FORMAT_UNKNOWN) == PLACED_TARGET_SAME); // the view description's format
    CHECK(match(w, w, DXGI_FORMAT_UNKNOWN) == PLACED_TARGET_SAME); // described with its flags
    CHECK(match(w, v, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) == PLACED_TARGET_OTHER_FORMAT);

    // Without a swizzle mode, a sampled description is laid out otherwise than the target.
    D3D12_RESOURCE_DESC1 unswizzled = w;
    unswizzled.Flags = D3D12_RESOURCE_FLAG_NONE;
    CHECK(match(w, unswizzled, DXGI_FORMAT_UNKNOWN) == PLACED_TARGET_OTHER_SHAPE);
    // Another bank rotation is another layout too.
    D3D12_RESOURCE_DESC1 rotated = v;
    rotated.Layout = (D3D12_TEXTURE_LAYOUT)((u32)v.Layout | 0x3000u);
    CHECK(match(w, rotated, DXGI_FORMAT_UNKNOWN) == PLACED_TARGET_OTHER_SHAPE);

    D3D12_RESOURCE_DESC1 other = v;
    other.Width = 1280;
    CHECK(match(w, other, DXGI_FORMAT_UNKNOWN) == PLACED_TARGET_OTHER_SHAPE);
    other = v;
    other.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; // other element size
    CHECK(match(w, other, DXGI_FORMAT_UNKNOWN) == PLACED_TARGET_OTHER_SHAPE);
    other = v;
    other.Format = DXGI_FORMAT_R32_UINT; // same element size, another family
    CHECK(match(w, other, DXGI_FORMAT_UNKNOWN) == PLACED_TARGET_OTHER_FORMAT);

    // Mips: console layouts put the smallest first, so the count must be the same; 0 is the full chain.
    D3D12_RESOURCE_DESC1 wm = texture_2d(1024, 512, 1, 11, DXGI_FORMAT_R16G16B16A16_FLOAT, rt);
    D3D12_RESOURCE_DESC1 vm = view_of(wm);
    CHECK(match(wm, vm, DXGI_FORMAT_UNKNOWN) == PLACED_TARGET_SAME);
    vm.MipLevels = 0;
    CHECK(match(wm, vm, DXGI_FORMAT_UNKNOWN) == PLACED_TARGET_SAME);
    vm.MipLevels = 1;
    CHECK(match(wm, vm, DXGI_FORMAT_UNKNOWN) == PLACED_TARGET_OTHER_SHAPE);

    // Arrays: the first slices of a target are viewable; more than it has aren't.
    D3D12_RESOURCE_DESC1 wa = texture_2d(512, 512, 6, 1, DXGI_FORMAT_R8G8B8A8_UNORM, rt);
    D3D12_RESOURCE_DESC1 va = view_of(wa);
    va.DepthOrArraySize = 2;
    CHECK(match(wa, va, DXGI_FORMAT_UNKNOWN) == PLACED_TARGET_SAME);
    va.DepthOrArraySize = 7;
    CHECK(match(wa, va, DXGI_FORMAT_UNKNOWN) == PLACED_TARGET_OTHER_SHAPE);
    // Volumes: depth is inside every mip, so it must be the same.
    D3D12_RESOURCE_DESC1 w3 = wa;
    w3.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    w3.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    D3D12_RESOURCE_DESC1 v3 = view_of(w3);
    CHECK(match(w3, v3, DXGI_FORMAT_UNKNOWN) == PLACED_TARGET_SAME);
    v3.DepthOrArraySize = 2;
    CHECK(match(w3, v3, DXGI_FORMAT_UNKNOWN) == PLACED_TARGET_OTHER_SHAPE);

    // Multisampled: the sample count is part of the layout.
    D3D12_RESOURCE_DESC1 ws = w;
    ws.SampleDesc.Count = 4;
    D3D12_RESOURCE_DESC1 vs = view_of(ws);
    CHECK(match(ws, vs, DXGI_FORMAT_UNKNOWN) == PLACED_TARGET_SAME);
    vs.SampleDesc.Count = 1;
    CHECK(match(ws, vs, DXGI_FORMAT_UNKNOWN) == PLACED_TARGET_OTHER_SHAPE);

    D3D12_RESOURCE_DESC1 denied = w;
    denied.Flags = (D3D12_RESOURCE_FLAGS)(rt | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
    CHECK(match(denied, view_of(denied), DXGI_FORMAT_UNKNOWN) == PLACED_TARGET_UNREADABLE);

    // Formats with stand-ins: their own family.
    D3D12_RESOURCE_DESC1 wf = texture_2d(256, 256, 1, 1, CONSOLE_FORMAT_R10G10B10_7E3_A2_FLOAT, rt);
    D3D12_RESOURCE_DESC1 vf = view_of(wf);
    CHECK(match(wf, vf, DXGI_FORMAT_UNKNOWN) == PLACED_TARGET_SAME);
    CHECK(match(wf, vf, DXGI_FORMAT_R10G10B10A2_UNORM) == PLACED_TARGET_OTHER_FORMAT);
}

static void test_depth_targets() {
    const D3D12_RESOURCE_FLAGS ds = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    D3D12_RESOURCE_DESC1 w = texture_2d(1920, 1080, 1, 1, DXGI_FORMAT_D32_FLOAT, ds);
    D3D12_RESOURCE_DESC1 v = view_of(w);
    CHECK(match(w, v, DXGI_FORMAT_UNKNOWN) == PLACED_TARGET_SAME);
    CHECK(match(w, v, DXGI_FORMAT_R32_FLOAT) == PLACED_TARGET_SAME);
    v.Format = DXGI_FORMAT_R32_FLOAT; // described in the format it is read in
    CHECK(match(w, v, DXGI_FORMAT_UNKNOWN) == PLACED_TARGET_SAME);

    D3D12_RESOURCE_DESC1 wds = texture_2d(1920, 1080, 1, 1, DXGI_FORMAT_D24_UNORM_S8_UINT, ds);
    D3D12_RESOURCE_DESC1 vds = view_of(wds);
    CHECK(match(wds, vds, DXGI_FORMAT_R24_UNORM_X8_TYPELESS) == PLACED_TARGET_SAME);
    CHECK(match(wds, vds, DXGI_FORMAT_X24_TYPELESS_G8_UINT) == PLACED_TARGET_STENCIL);

    D3D12_RESOURCE_DESC1 w16 = texture_2d(640, 360, 1, 1, CONSOLE_FORMAT_D16_UNORM_S8_UINT, ds);
    D3D12_RESOURCE_DESC1 v16 = view_of(w16);
    CHECK(match(w16, v16, CONSOLE_FORMAT_R16_UNORM_X8_TYPELESS) == PLACED_TARGET_SAME);
    CHECK(match(w16, v16, DXGI_FORMAT_R16_UNORM) == PLACED_TARGET_OTHER_FORMAT);
    CHECK(match(w16, v16, CONSOLE_FORMAT_X16_TYPELESS_G8_UINT) == PLACED_TARGET_STENCIL);
}

void test_placed_targets() {
    test_cast_families();
    test_colour_targets();
    test_depth_targets();
}
