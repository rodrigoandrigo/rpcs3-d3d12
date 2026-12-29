#pragma once
#include "D3D12PipelineProperties.h"
#include "D3D12ShaderCache.h"
#include <fstream>
#include <cstdlib>
#include <mutex>

namespace d3d12
{
// Diagnostic only, once per newly materialized PSO, never per draw.
inline void trace_pipeline_variant(const D3D12PipelineProperties& state,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc, std::uint64_t create_us)
{
    static std::mutex mutex;
    std::lock_guard lock(mutex);
    static std::ofstream out=[]
    {
        std::ofstream file;
        const char* root=std::getenv("RPCS3_XBOX_TEST_ROOT");
        if(root && std::ifstream(std::string(root)+"/profile-renderer").good())
            file.open(std::string(root)+"/pipeline-variants.jsonl");
        return file;
    }();
    if(!out.is_open()) return;
    out<<"{\"tick_ms\":"<<GetTickCount64()<<",\"vs\":"<<fnv64(desc.VS.pShaderBytecode,desc.VS.BytecodeLength)
       <<",\"ps\":"<<fnv64(desc.PS.pShaderBytecode,desc.PS.BytecodeLength)<<",\"create_us\":"<<create_us;
    const auto fields=[&](const char* name,const auto& values)
    {
        out<<",\""<<name<<"\":[";
        bool first=true;for(auto value:values){if(!first)out<<',';first=false;out<<value;}out<<']';
    };
    fields("raw",state.key(false));fields("effective",state.key());out<<"}\n";out.flush();
}
}
