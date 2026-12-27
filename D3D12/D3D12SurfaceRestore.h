#pragma once
#include "D3D12ResourceStates.h"
#include "D3D12MSAA.h"
#include "D3D12TransferCompute.h"
#include <array>
#include <span>
#include <utility>
#include <cstdlib>

namespace d3d12
{
// Resources and descriptors stay alive through the submission fence.
struct restored_surface
{
    Microsoft::WRL::ComPtr<ID3D12Resource> pixels, stencil, upload;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> srv, target;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
    std::array<Microsoft::WRL::ComPtr<ID3D12PipelineState>, 8> stencil_planes{};
    UINT draw_count = 0;
    std::array<std::shared_ptr<gpu_transfer>,2> converted{};
};

enum class zeta_restore_planes { all, depth_only, stencil_only };

struct raw_zeta_restore_plan
{
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT planes[2]{};
    UINT64 bytes = 0, depth_bytes = 0;
    UINT width = 0, height = 0, depth_word = 0, plane_count = 0;
};

inline raw_zeta_restore_plan plan_raw_zeta_restore(ID3D12Device* device, const D3D12_RESOURCE_DESC& desc)
{
    static const bool enabled = []
    {
        const auto* flag = std::getenv("RSX_D3D12_NATIVE_ZETA_RESTORE");
        return flag && flag[0] == '1' && !flag[1];
    }();
    if (!enabled || desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1 ||
        desc.MipLevels != 1 || desc.DepthOrArraySize != 1 || !(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ||
        (desc.Format != DXGI_FORMAT_R24G8_TYPELESS && desc.Format != DXGI_FORMAT_R16_TYPELESS &&
            desc.Format != DXGI_FORMAT_R32_TYPELESS && desc.Format != DXGI_FORMAT_R32G8X24_TYPELESS) ||
        desc.Width > UINT_MAX)
        return {};
    raw_zeta_restore_plan result;
    const bool z24 = desc.Format == DXGI_FORMAT_R24G8_TYPELESS;
    const bool d32 = desc.Format == DXGI_FORMAT_R32_TYPELESS || desc.Format == DXGI_FORMAT_R32G8X24_TYPELESS;
    const bool stencil_plane = z24 || desc.Format == DXGI_FORMAT_R32G8X24_TYPELESS;
    result.depth_word = z24 || d32 ? 4 : 2;
    result.plane_count = stencil_plane ? 2 : 1;
    if (format_contract::subresource_count(device, desc) != result.plane_count)
        return {};
    UINT rows[2]{};
    UINT64 active[2]{}, end[2]{}, total = 0;
    device->GetCopyableFootprints(&desc, 0, result.plane_count, 0, result.planes, rows, active, &total);
    const auto& depth = result.planes[0].Footprint;
    const auto& stencil = result.planes[1].Footprint;
    // Planar staging uses the R32/R8 families, not the R24/X24
    // shader-view formats. The D24 word has a zero high byte.
    const bool valid_depth = z24
        ? depth.Format == DXGI_FORMAT_R32_TYPELESS || depth.Format == DXGI_FORMAT_R32_UINT
        : d32 ? depth.Format == DXGI_FORMAT_R32_TYPELESS || depth.Format == DXGI_FORMAT_D32_FLOAT
              : depth.Format == DXGI_FORMAT_R16_TYPELESS || depth.Format == DXGI_FORMAT_D16_UNORM;
    if (!valid_depth || active[0] != desc.Width * result.depth_word ||
        (stencil_plane && ((stencil.Format != DXGI_FORMAT_R8_TYPELESS && stencil.Format != DXGI_FORMAT_R8_UINT) ||
            active[1] != desc.Width)))
        return {};
    for (UINT i = 0; i < result.plane_count; ++i)
    {
        const auto& plane = result.planes[i].Footprint;
        if (plane.Width != desc.Width || plane.Height != desc.Height || plane.Depth != 1 || rows[i] != desc.Height ||
            !format_contract::checked_footprint(result.planes[i], rows[i], active[i], total, end[i]))
            return {};
    }
    if ((stencil_plane && result.planes[1].Offset < end[0]) || end[result.plane_count - 1] > SIZE_MAX)
        return {};
    result.depth_bytes = end[0];
    result.bytes = end[result.plane_count - 1];
    result.width = static_cast<UINT>(desc.Width);
    result.height = desc.Height;
    return result;
}

// A legacy shader-depth path is not a bit-preserving oracle for
// out-of-range values. Do not switch to a raw D32S8 restore unless
// every decoded depth is a finite, nonnegative value at most one.
inline constexpr bool raw_d32_depth_word_in_unit_range(std::uint32_t bits)
{
    return bits <= 0x3f800000u;
}

inline bool raw_d32_depth_in_unit_range(std::span<const std::byte> words)
{
    if (words.empty() || words.size() % 4)
        return false;
    for (std::size_t i = 0; i < words.size(); i += 4)
    {
        std::uint32_t bits;
        std::memcpy(&bits, words.data() + i, 4);
        if (!raw_d32_depth_word_in_unit_range(bits))
            return false;
    }
    return true;
}

inline Microsoft::WRL::ComPtr<ID3D12Resource> allocate_surface_reload_upload(ID3D12Device* device, UINT64 bytes)
{
    Microsoft::WRL::ComPtr<ID3D12Resource> upload;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = bytes;
    buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    readback_check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(upload.GetAddressOf())));
    return upload;
}

inline UINT64 raw_zeta_upload_bytes(const raw_zeta_restore_plan& plan, zeta_restore_planes selection)
{
    if (!plan.bytes || (selection != zeta_restore_planes::all && plan.plane_count != 2))
        return 0;
    if (selection == zeta_restore_planes::depth_only)
        return plan.depth_bytes;
    if (selection == zeta_restore_planes::stencil_only)
        return plan.bytes - plan.planes[1].Offset;
    return plan.bytes;
}

inline std::shared_ptr<restored_surface> restore_raw_zeta(ID3D12Device* device, ID3D12GraphicsCommandList* commands,
    ID3D12Resource* destination, const raw_zeta_restore_plan& plan, std::span<const std::byte> pixels,
    std::span<const std::byte> stencil, zeta_restore_planes selection = zeta_restore_planes::all,
    ID3D12Resource* reserved_upload = nullptr, const guest_surface_source* encoded = nullptr)
{
    const bool stencil_only = selection == zeta_restore_planes::stencil_only;
    const bool depth_only = selection == zeta_restore_planes::depth_only;
    const auto texels = std::size_t(plan.width) * plan.height;
    if (!plan.bytes || !texels || (!encoded && (pixels.size() != (stencil_only ? 0 : texels * plan.depth_word) ||
        stencil.size() != (!depth_only && plan.plane_count == 2 ? texels : 0) ||
        (selection != zeta_restore_planes::all && plan.plane_count != 2))))
        throw std::invalid_argument("Invalid raw Z/S restore payload");
    auto result = std::make_shared<restored_surface>();
    const UINT64 base = stencil_only ? plan.planes[1].Offset : 0;
    const auto bytes = raw_zeta_upload_bytes(plan, selection);
    if(!bytes)throw std::invalid_argument("Invalid raw Z/S plane selection");
    if (reserved_upload)
    {
        const auto desc = reserved_upload->GetDesc();
        if(desc.Dimension!=D3D12_RESOURCE_DIMENSION_BUFFER||desc.Width!=bytes)throw std::invalid_argument("Invalid reserved Z/S upload");
        result->upload = reserved_upload;
    }
    else if(!encoded)
        result->upload = allocate_surface_reload_upload(device, bytes);
    if(encoded){
        for(UINT plane=stencil_only?1u:0u;plane<(depth_only?1u:plan.plane_count);++plane)
            result->converted[plane]=prepare_gpu_upload(device,*encoded,plane?transfer_codec::stencil4:encoded->codec,
                plan.width,plan.height,plane?1:plan.depth_word,plan.planes[plane].Footprint.RowPitch,
                    result->converted[0]?result->converted[0]->input.Get():reserved_upload&&reserved_upload->GetDesc().Width>=((encoded->bytes.size()+3)&~usz(3))?reserved_upload:nullptr);
        for(auto& work:result->converted)if(work)record_gpu_transfer(commands,*work);
    }else{
    void* data = nullptr;
    const D3D12_RANGE no_read{};
    readback_check(result->upload->Map(0, &no_read, &data));
    std::memset(data, 0, static_cast<std::size_t>(bytes));
    auto* mapped = static_cast<std::byte*>(data);
    for (UINT y = 0; y < plan.height; ++y)
    {
        const auto at = std::size_t(y) * plan.width;
        if (!stencil_only)
        {
            auto* z = mapped + plan.planes[0].Offset + UINT64(y) * plan.planes[0].Footprint.RowPitch;
            std::memcpy(z, pixels.data() + at * plan.depth_word, std::size_t(plan.width) * plan.depth_word);
        }
        if (!depth_only && plan.plane_count == 2)
        {
            auto* s = mapped + (plan.planes[1].Offset - base) + UINT64(y) * plan.planes[1].Footprint.RowPitch;
            std::memcpy(s, stencil.data() + at, plan.width);
        }
    }
    result->upload->Unmap(0, nullptr);
    }
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {destination, stencil_only ? 1u : depth_only ? 0u : D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_DEST};
    d3d12::barriers::record(commands, 1, &barrier);
    // Depth/stencil planes are distinct full subresources.
    for (UINT i = stencil_only ? 1u : 0u; i < (depth_only ? 1u : plan.plane_count); ++i)
    {
        D3D12_TEXTURE_COPY_LOCATION from{}, to{};
        from.pResource = encoded?result->converted[i]->output.Get():result->upload.Get();
        from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        from.PlacedFootprint = plan.planes[i];
        from.PlacedFootprint.Offset = encoded?0:from.PlacedFootprint.Offset-base;
        to.pResource = destination;
        to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        to.SubresourceIndex = i;
        commands->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    }
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    d3d12::barriers::record(commands, 1, &barrier);
    return result;
}

// Inverse of expand_samples: import the guest's expanded 2x1/2x2 grid,
// including per-sample depth and stencil. Uses no desktop-only API.
// Changes all graphics bindings; the caller must rebind its draw state.
// Formats that can consume the decoded guest rows directly at 1x.
// This is not a predicate for shader-based or multisample restore.
inline constexpr UINT bit_exact_color_restore_word(DXGI_FORMAT format)
{
    switch (format)
    {
    case DXGI_FORMAT_R8_UNORM: return 1;
    case DXGI_FORMAT_B5G6R5_UNORM:
    case DXGI_FORMAT_R8G8_UNORM: return 2;
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_R32_FLOAT: return 4;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return 8;
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return 16;
    default: return 0;
    }
}

struct raw_color_restore_plan
{
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT placed{};
    UINT rows = 0;
    UINT64 row_bytes = 0, padded_bytes = 0;
};

// Plan from the actual destination, not the pitch of guest RAM.
// Check the unpadded device size, then allocate the padded last row.
inline raw_color_restore_plan plan_raw_color_restore(ID3D12Device* device, const D3D12_RESOURCE_DESC& desc,
    bool exact_abgr8 = false)
{
    // R8G8B8A8 also backs X/forced-alpha guest formats. Admit raw
    // rows only when the caller proved exact A8B8G8R8 guest storage.
    const auto word = exact_abgr8 && desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM
        ? 4u : bit_exact_color_restore_word(desc.Format);
    if (!word || desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        !desc.Width || desc.Width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        !desc.Height || desc.Height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        desc.SampleDesc.Count != 1 || desc.MipLevels != 1 || desc.DepthOrArraySize != 1 ||
        !(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) ||
        (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ||
        format_contract::subresource_count(device, desc) != 1)
        return {};
    raw_color_restore_plan plan{};
    UINT64 total = 0;
    device->GetCopyableFootprints(&desc, 0, 1, 0, &plan.placed, &plan.rows, &plan.row_bytes, &total);
    const auto& f = plan.placed.Footprint;
    if (plan.placed.Offset || f.Format != desc.Format || f.Width != desc.Width ||
        f.Height != desc.Height || f.Depth != 1 || plan.rows != desc.Height ||
        plan.row_bytes != desc.Width * word ||
        !format_contract::checked_footprint(plan.placed, plan.rows, plan.row_bytes, total, plan.padded_bytes) ||
        plan.padded_bytes > SIZE_MAX)
        return {};
    return plan;
}

inline void record_raw_color_copy(ID3D12GraphicsCommandList* commands, ID3D12Resource* destination,
    ID3D12Resource* upload, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& placed)
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {destination, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST};
    d3d12::barriers::record(commands, 1, &barrier);
    D3D12_TEXTURE_COPY_LOCATION source{};
    source.pResource = upload;
    source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    source.PlacedFootprint = placed;
    D3D12_TEXTURE_COPY_LOCATION target{};
    target.pResource = destination;
    target.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    commands->CopyTextureRegion(&target, 0, 0, 0, &source, nullptr);
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    d3d12::barriers::record(commands, 1, &barrier);
}

struct prepared_color_reload
{
    Microsoft::WRL::ComPtr<ID3D12Resource> destination;
    raw_color_restore_plan plan{};
    Microsoft::WRL::ComPtr<ID3D12Resource> upload;
};

inline prepared_color_reload reserve_color_reload(ID3D12Device* device, ID3D12Resource* destination,
    UINT64& budget, bool exact_abgr8 = false)
{
    prepared_color_reload prepared{};
    prepared.plan = plan_raw_color_restore(device, destination->GetDesc(), exact_abgr8);
    const auto bytes = prepared.plan.padded_bytes;
    if (!bytes || bytes > budget)
        return {};
    prepared.upload = allocate_surface_reload_upload(device, bytes);
    prepared.destination = destination;
    budget -= bytes;
    return prepared;
}

inline void fill_reserved_color_reload(const prepared_color_reload& prepared, std::span<const std::byte> pixels)
{
    const auto& plan = prepared.plan;
    ensure(prepared.upload && plan.padded_bytes && pixels.size() == plan.row_bytes * plan.rows);
    std::byte* mapped = nullptr;
    D3D12_RANGE no_read{};
    readback_check(prepared.upload->Map(0, &no_read, reinterpret_cast<void**>(&mapped)));
    for (UINT y = 0; y < plan.rows; ++y)
        std::memcpy(mapped + plan.placed.Offset + std::size_t(y) * plan.placed.Footprint.RowPitch,
            pixels.data() + std::size_t(y) * plan.row_bytes, std::size_t(plan.row_bytes));
    prepared.upload->Unmap(0, nullptr);
}

inline std::shared_ptr<restored_surface> restore_surface(ID3D12Device* device,
    ID3D12GraphicsCommandList* commands, ID3D12Resource* destination,
    DXGI_FORMAT typed_format, std::span<const std::byte> pixels,
    std::span<const std::byte> stencil = {}, sample_pipeline_cache* cache = nullptr, const guest_surface_source* encoded = nullptr)
{
    using Microsoft::WRL::ComPtr;
    auto result = std::make_shared<restored_surface>();
    const auto desc = destination->GetDesc();
    const bool depth = (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
    const UINT count = desc.SampleDesc.Count;
    if (count != 1 && count != 2 && count != 4) throw std::invalid_argument("Unsupported surface sample count");
    const UINT sx = count == 1 ? 1 : 2, sy = count == 4 ? 2 : 1;
    const UINT width = UINT(desc.Width) * sx, height = desc.Height * sy;
    const bool has_stencil = encoded?encoded->has_stencil:!stencil.empty();
    if (has_stencil && (!depth || (!encoded&&stencil.size() != std::size_t(width) * height)))
        throw std::invalid_argument("Invalid surface stencil grid");
    D3D12_RESOURCE_DESC input{};
    input.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    input.Width = width; input.Height = height;
    input.DepthOrArraySize = input.MipLevels = 1;
    input.SampleDesc.Count = 1;
    input.Format = depth ? DXGI_FORMAT_R32_FLOAT : typed_format;
    // Preserve the already packed host bytes without running a shader.
    // Float payloads need this for NaNs; packed integer formats take
    // the same bit-exact route when restored from guest RAM.
    const bool exact_typed_color = !depth && count == 1 && desc.Format == typed_format &&
        bit_exact_color_restore_word(typed_format);
    const auto raw = exact_typed_color ? plan_raw_color_restore(device, desc) : raw_color_restore_plan{};
    if (exact_typed_color && !raw.padded_bytes)
        throw std::invalid_argument("Invalid exact color restore footprint");
    D3D12_HEAP_PROPERTIES heap{}; heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    if (!exact_typed_color)
        readback_check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &input,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(result->pixels.GetAddressOf())));
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprints[2]{};
    UINT rows[2]{}; UINT64 row_bytes[2]{}, sizes[2]{};
    if (exact_typed_color)
    {
        footprints[0] = raw.placed;
        rows[0] = raw.rows;
        row_bytes[0] = raw.row_bytes;
    }
    else
        device->GetCopyableFootprints(&input, 0, 1, 0, &footprints[0], &rows[0], &row_bytes[0], &sizes[0]);
    if (!encoded&&pixels.size() != row_bytes[0] * rows[0]) throw std::invalid_argument("Invalid surface pixel grid");
    if (has_stencil)
    {
        input.Format = DXGI_FORMAT_R8_UINT;
        readback_check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &input,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(result->stencil.GetAddressOf())));
        device->GetCopyableFootprints(&input, 0, 1, (sizes[0] + 511) & ~511ull,
            &footprints[1], &rows[1], &row_bytes[1], &sizes[1]);
    }
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = exact_typed_color ? raw.padded_bytes : has_stencil
        ? footprints[1].Offset + UINT64(footprints[1].Footprint.RowPitch) * rows[1]
        : UINT64(footprints[0].Footprint.RowPitch) * rows[0];
    buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1; buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if(encoded){
        for(UINT plane=0;plane<(has_stencil?2u:1u);++plane)
            result->converted[plane]=prepare_gpu_upload(device,*encoded,plane?transfer_codec::stencil4:encoded->codec,
                width,height,UINT(row_bytes[plane]/width),footprints[plane].Footprint.RowPitch,plane?result->converted[0]->input.Get():nullptr);
    }else{
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    readback_check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(result->upload.GetAddressOf())));
    std::byte* mapped = nullptr; D3D12_RANGE no_read{};
    readback_check(result->upload->Map(0, &no_read, reinterpret_cast<void**>(&mapped)));
    for (UINT plane = 0; plane < (has_stencil ? 2u : 1u); ++plane)
    {
        const auto bytes = plane ? stencil : pixels;
        for (UINT y = 0; y < rows[plane]; ++y)
            std::memcpy(mapped + footprints[plane].Offset + std::size_t(y) * footprints[plane].Footprint.RowPitch,
                bytes.data() + std::size_t(y) * row_bytes[plane], std::size_t(row_bytes[plane]));
    }
    result->upload->Unmap(0, nullptr);
    }
    if (exact_typed_color)
    {
        if(encoded)record_gpu_transfer(commands,*result->converted[0]);
        record_raw_color_copy(commands, destination, encoded?result->converted[0]->output.Get():result->upload.Get(), raw.placed);
        return result;
    }
    D3D12_DESCRIPTOR_HEAP_DESC dh{};
    dh.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; dh.NumDescriptors = 2;
    dh.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    readback_check(device->CreateDescriptorHeap(&dh, IID_PPV_ARGS(result->srv.GetAddressOf())));
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{}; srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; srv.Texture2D.MipLevels = 1;
    srv.Format = depth ? DXGI_FORMAT_R32_FLOAT : typed_format;
    auto handle = result->srv->GetCPUDescriptorHandleForHeapStart();
    device->CreateShaderResourceView(result->pixels.Get(), &srv, handle);
    handle.ptr += device->GetDescriptorHandleIncrementSize(dh.Type);
    srv.Format = DXGI_FORMAT_R8_UINT;
    device->CreateShaderResourceView(has_stencil ? result->stencil.Get() : nullptr, &srv, handle);
    dh.Type = depth ? D3D12_DESCRIPTOR_HEAP_TYPE_DSV : D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    dh.NumDescriptors = 1; dh.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    readback_check(device->CreateDescriptorHeap(&dh, IID_PPV_ARGS(result->target.GetAddressOf())));
    const auto target_handle = result->target->GetCPUDescriptorHandleForHeapStart();
    if (depth)
    {
        D3D12_DEPTH_STENCIL_VIEW_DESC dsv{}; dsv.Format = typed_format;
        dsv.ViewDimension = count == 1 ? D3D12_DSV_DIMENSION_TEXTURE2D : D3D12_DSV_DIMENSION_TEXTURE2DMS;
        device->CreateDepthStencilView(destination, &dsv, target_handle);
    }
    else device->CreateRenderTargetView(destination, nullptr, target_handle);
    std::array<bool,256> values{};
    UINT unique_values = 0, stencil_bits = 0;
    for (auto byte : stencil)
    {
        const UINT value = std::to_integer<UINT>(byte);
        if (!values[value]) { values[value] = true; ++unique_values; }
        stencil_bits |= value;
    }
    if(encoded&&has_stencil){unique_values=256;stencil_bits=255;}
    if (!has_stencil) values[0] = true;
    // Dense stencil images need at most one depth pass and eight masked
    // stencil passes, rather than a full-screen pass for each of 256 values.
    const bool bitwise = has_stencil && unique_values > 9;
    const std::uint64_t key = std::uint64_t(typed_format) | (std::uint64_t(count) << 16) |
        (std::uint64_t(desc.SampleDesc.Quality) << 24) | (std::uint64_t(depth) << 56) | (std::uint64_t(has_stencil) << 57) | (std::uint64_t(bitwise) << 58);
    if (cache)
    {
        if (cache->device && cache->device != device) throw std::runtime_error("Surface restore cache belongs to another device");
        cache->device = device;
        if (const auto found = cache->restore_entries.find(key); found != cache->restore_entries.end())
        { result->root = found->second.root; result->pipeline = found->second.pipeline; result->stencil_planes = found->second.stencil_planes; }
    }
    if (!result->pipeline)
    {
    D3D12_DESCRIPTOR_RANGE range{}; range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; range.NumDescriptors = 2;
    D3D12_ROOT_PARAMETER parameters[2]{};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[0].DescriptorTable = {1, &range}; parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[1].Constants.Num32BitValues = 1; parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC signature{}; signature.NumParameters = 2; signature.pParameters = parameters;
    ComPtr<ID3DBlob> blob, errors, vs, ps;
    readback_check(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors));
    readback_check(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(result->root.GetAddressOf())));
    const std::string vertex = "float4 main(uint id:SV_VertexID):SV_POSITION {float2 p=float2((id<<1)&2,id&2);return float4(p*float2(2,-2)+float2(-1,1),0,1);}";
    const std::string grid = "uint2 p=uint2(pos.xy)*uint2(" + std::to_string(sx) + "," + std::to_string(sy) + ")+uint2(s%" + std::to_string(sx) + ",s/" + std::to_string(sx) + ");";
    const std::string fragment = depth
        ? "Texture2D<float> image:register(t0);Texture2D<uint> stencil:register(t1);cbuffer ref:register(b0){uint value;}float main(float4 pos:SV_POSITION,uint s:SV_SampleIndex):SV_DEPTH{" + grid + (has_stencil && !bitwise ? "if(stencil.Load(int3(p,0))!=value)discard;" : "") + "return image.Load(int3(p,0));}"
        : "Texture2D<float4> image:register(t0);float4 main(float4 pos:SV_POSITION,uint s:SV_SampleIndex):SV_TARGET{" + grid + "return image.Load(int3(p,0));}";
    readback_check(D3DCompile(vertex.data(), vertex.size(), "surface-restore-vs", nullptr, nullptr, "main", "vs_5_0", 0, 0, &vs, &errors));
    readback_check(D3DCompile(fragment.data(), fragment.size(), "surface-restore-ps", nullptr, nullptr, "main", "ps_5_0", 0, 0, &ps, errors.ReleaseAndGetAddressOf()));
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
    pso.pRootSignature = result->root.Get(); pso.VS = {vs->GetBufferPointer(), vs->GetBufferSize()}; pso.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso.RasterizerState.DepthClipEnable = TRUE; pso.RasterizerState.MultisampleEnable = count > 1;
    auto& blend = pso.BlendState.RenderTarget[0]; blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    blend.SrcBlend = blend.SrcBlendAlpha = D3D12_BLEND_ONE; blend.DestBlend = blend.DestBlendAlpha = D3D12_BLEND_ZERO;
    blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD; blend.LogicOp = D3D12_LOGIC_OP_NOOP;
    pso.DepthStencilState.DepthEnable = depth; pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    pso.DepthStencilState.StencilEnable = has_stencil && !bitwise; pso.DepthStencilState.StencilReadMask = pso.DepthStencilState.StencilWriteMask = 255;
    pso.DepthStencilState.FrontFace = pso.DepthStencilState.BackFace =
        {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_REPLACE, D3D12_COMPARISON_FUNC_ALWAYS};
    pso.SampleMask = UINT_MAX; pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.SampleDesc = desc.SampleDesc;
    if (depth) pso.DSVFormat = typed_format; else {pso.NumRenderTargets = 1; pso.RTVFormats[0] = typed_format;}
    readback_check(device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(result->pipeline.GetAddressOf())));
    if (bitwise)
    {
        const std::string bits = "Texture2D<uint> stencil:register(t1);cbuffer ref:register(b0){uint value;}void main(float4 pos:SV_POSITION,uint s:SV_SampleIndex){" + grid + "if((stencil.Load(int3(p,0))&value)==0)discard;}";
        readback_check(D3DCompile(bits.data(), bits.size(), "surface-restore-stencil", nullptr, nullptr, "main", "ps_5_0", 0, 0, ps.ReleaseAndGetAddressOf(), errors.ReleaseAndGetAddressOf()));
        pso.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        pso.DepthStencilState.DepthEnable = FALSE;
        pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        pso.DepthStencilState.StencilEnable = TRUE;
        for (UINT bit = 0; bit < 8; ++bit)
        {
            pso.DepthStencilState.StencilWriteMask = UINT8(1u << bit);
            readback_check(device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(result->stencil_planes[bit].GetAddressOf())));
        }
    }
    if (cache)
    {
        // Submitted passes retain references even when a bounded cache evicts.
        if (cache->restore_entries.size() >= 64) cache->restore_entries.clear();
        cache->restore_entries.emplace(key, sample_pipeline_cache::shaders{result->root,result->pipeline,result->stencil_planes});
    }
    }
    // Create all fallible shader/descriptor state before commands
    // reference resources still owned only by this restore.
    for (UINT plane = 0; plane < (has_stencil ? 2u : 1u); ++plane)
    {
        auto* image = plane ? result->stencil.Get() : result->pixels.Get();
        if(encoded)record_gpu_transfer(commands,*result->converted[plane]);
        D3D12_TEXTURE_COPY_LOCATION source{}; source.pResource = encoded?result->converted[plane]->output.Get():result->upload.Get();
        source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; source.PlacedFootprint = footprints[plane];
        if(encoded)source.PlacedFootprint.Offset=0;
        D3D12_TEXTURE_COPY_LOCATION target{}; target.pResource = image;
        target.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        commands->CopyTextureRegion(&target, 0, 0, 0, &source, nullptr);
        D3D12_RESOURCE_BARRIER barrier{}; barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {image, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
        d3d12::barriers::record(commands,1, &barrier);
    }
    if (depth)
    {
        // A newly allocated depth resource has no established sample pattern.
        // Establish it before any depth draw (optimized clear metadata alone
        // does not initialize the surface).
        commands->ClearDepthStencilView(target_handle, has_stencil
            ? D3D12_CLEAR_FLAGS(D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL)
            : D3D12_CLEAR_FLAG_DEPTH, 0.f, 0, 0, nullptr);
    }
    ID3D12DescriptorHeap* descriptors = result->srv.Get(); commands->SetDescriptorHeaps(1, &descriptors);
    commands->SetGraphicsRootSignature(result->root.Get()); commands->SetPipelineState(result->pipeline.Get());
    commands->SetGraphicsRootDescriptorTable(0, result->srv->GetGPUDescriptorHandleForHeapStart());
    const D3D12_VIEWPORT viewport{0,0,float(desc.Width),float(desc.Height),0,1};
    const D3D12_RECT scissor{0,0,LONG(desc.Width),LONG(desc.Height)};
    commands->RSSetViewports(1,&viewport); commands->RSSetScissorRects(1,&scissor);
    commands->OMSetRenderTargets(depth ? 0 : 1, depth ? nullptr : &target_handle, TRUE, depth ? &target_handle : nullptr);
    commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    if (bitwise)
    {
        commands->SetGraphicsRoot32BitConstant(1,0,0);
        commands->DrawInstanced(3,1,0,0); ++result->draw_count;
        commands->OMSetStencilRef(255);
        for (UINT bit = 0; bit < 8; ++bit) if (stencil_bits & (1u << bit))
        {
            commands->SetPipelineState(result->stencil_planes[bit].Get());
            commands->SetGraphicsRoot32BitConstant(1,1u << bit,0);
            commands->DrawInstanced(3,1,0,0); ++result->draw_count;
        }
        return result;
    }
    for (UINT value = 0; value < values.size(); ++value) if (values[value])
    {
        commands->OMSetStencilRef(value); commands->SetGraphicsRoot32BitConstant(1,value,0);
        commands->DrawInstanced(3,1,0,0); ++result->draw_count;
    }
    return result;
}
}
