// Adapted from ps3recomp rsxc_scene.inc (MIT).
// Copyright (c) 2026 Ned Heller / sp00nznet. See ps3recomp-LICENSE.txt.
#pragma once
#include "D3D12TemporalCamera.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>
namespace d3d12::temporal
{
// Non-owning CPU records. GPU resources must remain owned by the renderer.
// IDs must identify a resource incarnation, not a reusable guest address alone.
struct sampled_surface
{
    std::uint64_t id = 0;
    std::uint32_t width = 0, height = 0;
    bool scene_format = false; // canonical RGBA8 or RGBA16F
};
struct scene_draw
{
    std::uint64_t color = 0, depth = 0;
    bool depth_test = false, depth_write = false, blend = false, clear = false;
    unsigned color_mask = 0;
    bool camera_present = false;
    camera_constants camera{};
    std::array<sampled_surface,16> sampled{};
};
enum class scene_status { ready, no_copy, insufficient_area, format, no_scene, no_depth, no_camera };
struct selected_scene
{
    sampled_surface surface{};
    std::uint64_t depth = 0;
    std::size_t copy_draw = 0, last_draw = 0, camera_draw = 0, draw_count = 0;
    scene_camera camera{};
    camera_constants constants{};
};
// Same conservative scene policy as the donor, independent of replay ownership.
// No fallback camera is synthesized. On failure, output is cleared.
inline scene_status select_scene(const std::vector<scene_draw>& draws,
    std::uint64_t display, std::uint32_t width, std::uint32_t height,
    selected_scene& output)
{
    output = {};
    selected_scene result{};
    if (!display || !width || !height) return scene_status::no_copy;
    bool found = false;
    for (std::size_t i = draws.size(); i-- > 0;)
    {
        const auto& draw = draws[i];
        if (draw.clear || draw.color != display || !(draw.color_mask & 7)) continue;
        std::uint64_t area = 0;
        for (const auto& sample : draw.sampled)
        {
            const auto next = std::uint64_t(sample.width) * sample.height;
            if (sample.id && sample.id != display && next > area)
            { area = next; result.surface = sample; }
        }
        if (area) { result.copy_draw = i; found = true; break; }
    }
    if (!found) return scene_status::no_copy;
    // ceil(display area / 4) avoids overflow for full-width uint32 dimensions.
    const auto display_area = std::uint64_t(width) * height;
    const auto minimum_area = display_area / 4 + (display_area % 4 != 0);
    if (std::uint64_t(result.surface.width) * result.surface.height < minimum_area)
        return scene_status::insufficient_area;
    if (!result.surface.scene_format) return scene_status::format;
    std::size_t last_depth = draws.size();
    for (std::size_t i = 0; i < result.copy_draw; ++i)
    {
        const auto& draw = draws[i];
        if (draw.clear || draw.color != result.surface.id || !draw.depth_test) continue;
        ++result.draw_count; result.last_draw = i;
        if (draw.depth_write) last_depth = i;
    }
    if (result.draw_count < 16) return scene_status::no_scene;
    if (last_depth == draws.size() || !draws[last_depth].depth) return scene_status::no_depth;
    result.depth = draws[last_depth].depth;
    for (std::size_t i = last_depth + 1; i-- > 0;)
    {
        const auto& draw = draws[i];
        if (draw.clear || draw.color != result.surface.id || draw.depth != result.depth ||
            !draw.depth_test || !draw.depth_write || draw.blend || !draw.camera_present) continue;
        if (!reconstruct_camera(draw.camera, result.camera)) continue;
        result.camera_draw = i; result.constants = draw.camera; output = result; return scene_status::ready;
    }
    return scene_status::no_camera;
}
}
