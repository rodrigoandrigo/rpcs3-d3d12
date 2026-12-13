#pragma once
#include <cstdint>
#include <stdexcept>
namespace d3d12
{
struct vertex_upload_window { uint32_t first, count; };
// Keep original indices/SV_VertexID. Only omit the unused prefix in the raw
// stream; the shader subtracts this base for unit-frequency array attributes.
inline vertex_upload_window plan_vertex_window(uint32_t minimum,uint32_t end,bool supported)
{
    if(!end || minimum>=end)throw std::invalid_argument("Invalid vertex upload window");
    const uint32_t first=supported?minimum:0;
    return {first,end-first};
}
}
