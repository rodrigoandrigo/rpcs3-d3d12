#pragma once
#include <d3d12.h>
#include <cstdint>
#include <cstddef>
#include <vector>
#include <stdexcept>
#include <algorithm>

namespace d3d12
{
// RSX primitive IDs; integration asserts these against gcm_enums.h.
// Strip/fan assembly adapted from ps3recomp rsx_index_strip.h (MIT).
// Copyright (c) 2026 Ned Heller / sp00nznet. See ps3recomp-LICENSE.txt.
enum class primitive : unsigned { points=1,lines,line_loop,line_strip,triangles,triangle_strip,triangle_fan,quads,quad_strip,polygon };
struct assembled_indices
{
    std::vector<uint32_t> values;
    D3D12_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    uint32_t maximum = 0;
    uint32_t minimum = UINT32_MAX;
};
inline uint64_t assembly_capacity(primitive mode,uint32_t count)
{
    switch(mode)
    {
    case primitive::points:case primitive::lines:case primitive::triangles:return count;
    case primitive::line_strip:return count ? uint64_t(count-1)*2 : 0;
    case primitive::line_loop:return uint64_t(count)*2;
    case primitive::triangle_strip:case primitive::triangle_fan:case primitive::polygon:return count>=3 ? uint64_t(count-2)*3 : 0;
    case primitive::quads:return uint64_t(count/4)*6;
    case primitive::quad_strip:return count>=4 ? uint64_t((count-2)/2)*6 : 0;
    }
    throw std::invalid_argument("Invalid RSX primitive");
}
template<class Read> assembled_indices assemble_indices(primitive mode,uint32_t count,Read&& read,bool restart=false,uint32_t cut=0)
{
    assembled_indices out;
    const uint64_t capacity=assembly_capacity(mode,count);
    if(capacity>UINT32_MAX/sizeof(uint32_t)) throw std::length_error("D3D12 expanded index view exceeds 32-bit byte size");
    out.values.reserve(size_t(capacity));
    out.topology=mode==primitive::points ? D3D_PRIMITIVE_TOPOLOGY_POINTLIST :
        (mode==primitive::lines||mode==primitive::line_loop||mode==primitive::line_strip) ? D3D_PRIMITIVE_TOPOLOGY_LINELIST : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    auto emit=[&](uint32_t index){out.values.push_back(index);out.maximum=(std::max)(out.maximum,index);out.minimum=(std::min)(out.minimum,index);};
    uint32_t first=0,previous=0,held=0,odd=0,pending[4]{};
    auto close_loop=[&]{if(mode==primitive::line_loop&&held>=2){emit(previous);emit(first);}};
    for(uint32_t i=0;i<count;++i)
    {
        const uint32_t index=read(i);
        if(restart&&index==cut)
        {
            // RPCS3 drops markers in disjoint native lists; connected and quad
            // assembly reset their incomplete tails at a marker.
            if(mode!=primitive::points&&mode!=primitive::lines&&mode!=primitive::triangles)
            {close_loop();held=odd=0;}
            continue;
        }
        switch(mode)
        {
        case primitive::points:emit(index);break;
        case primitive::lines:case primitive::triangles:case primitive::quads:
        {
            const unsigned group=mode==primitive::lines?2:mode==primitive::triangles?3:4;
            pending[held++]=index;
            if(held==group)
            {
                if(group==4){emit(pending[0]);emit(pending[1]);emit(pending[2]);emit(pending[2]);emit(pending[3]);emit(pending[0]);}
                else for(unsigned j=0;j<group;++j)emit(pending[j]);
                held=0;
            }
            break;
        }
        case primitive::line_strip:case primitive::line_loop:
            if(!held)first=index;else{emit(previous);emit(index);}previous=index;++held;break;
        case primitive::triangle_strip:case primitive::triangle_fan:case primitive::polygon:
            if(!held){first=index;held=1;break;}
            if(held==1){previous=index;held=2;break;}
            emit(mode==primitive::triangle_strip&&odd?previous:first);
            emit(mode==primitive::triangle_strip&&odd?first:previous);emit(index);
            if(mode==primitive::triangle_strip)first=previous;
            previous=index;odd^=1;break;
        case primitive::quad_strip:
            pending[held++]=index;
            if(held==4)
            {
                emit(pending[0]);emit(pending[1]);emit(pending[3]);
                emit(pending[0]);emit(pending[3]);emit(pending[2]);
                pending[0]=pending[2];pending[1]=pending[3];held=2;
            }
            break;
        }
    }
    close_loop();return out;
}
inline assembled_indices assemble_arrays(primitive mode,uint32_t count)
{
    return assemble_indices(mode,count,[](uint32_t i){return i;});
}
inline assembled_indices assemble_big_endian(primitive mode,const void* data,size_t bytes,unsigned width,bool restart,uint32_t cut)
{
    if((width!=2&&width!=4)||bytes%width||bytes/width>UINT32_MAX||(!data&&bytes))
        throw std::invalid_argument("Invalid guest index stream");
    const auto* source=static_cast<const uint8_t*>(data);
    return assemble_indices(mode,uint32_t(bytes/width),[&](uint32_t i){
        uint32_t value=0;for(unsigned b=0;b<width;++b)value=(value<<8)|source[size_t(i)*width+b];return value;
    },restart,cut);
}
}
