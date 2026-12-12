#pragma once
#include <array>
#include "D3D12RuntimeStatus.h"
#include <cstdint>
#include <iomanip>
#include <sstream>
#include <stdexcept>
namespace d3d12
{
// Owned by one recording list. No COM pointers or guest memory are retained.
class command_trace
{
    struct entry { const char* api="none";std::array<std::uint64_t,4> args{}; };
    std::array<entry,128> history{};
    std::uint64_t sequence=0;
    unsigned roots=0;
    bool indexed_ready=false;
    bool report_errors=true;
    [[noreturn]] void invalid(const char* message)
    { if(report_errors){runtime::publish_command_trace(json());runtime::close_context="recording_validation";runtime::failure(0x80070057,0,0,"recording.validation");}throw std::runtime_error(message); }
public:
    explicit command_trace(bool report=true):report_errors(report){}
    void root_signature(){roots=0;note("SetGraphicsRootSignature");}
    void reset(){sequence=0;roots=0;indexed_ready=false;note("BeginRecording");}
    void note(const char* api,std::uint64_t a=0,std::uint64_t b=0,std::uint64_t c=0,std::uint64_t d=0)
    {history[sequence++%history.size()]={api,{a,b,c,d}};}
    void root(unsigned slot,std::uint64_t handle)
    {if(slot>=8||!handle||(slot==1&&handle%256))invalid("Invalid D3D12 root binding");roots|=1u<<slot;note("SetGraphicsRoot",slot,handle);}
    void index(std::uint64_t address,unsigned bytes)
    {if(!address||!bytes||address%4||bytes%4)invalid("Invalid D3D12 index view");indexed_ready=true;note("IASetIndexBuffer",address,bytes);}
    void draw(bool indexed,unsigned count,unsigned descriptors,unsigned samplers)
    {
        note(indexed?"DrawIndexedInstanced":"DrawInstanced",count,roots,descriptors,samplers);
        if(roots!=255||!count||descriptors>50000||samplers>2048||(indexed&&!indexed_ready))
            invalid("Incomplete or invalid D3D12 draw bindings");
    }
    std::string json() const
    {
        std::ostringstream o;o<<"{\"recorded\":"<<sequence<<",\"roots\":"<<roots<<",\"indexed_ready\":"<<(indexed_ready?"true":"false")<<",\"commands\":[";
        const auto first=sequence>history.size()?sequence-history.size():0;
        for(auto i=first;i<sequence;++i){const auto& e=history[i%history.size()];if(i!=first)o<<',';o<<"{\"n\":"<<i<<",\"api\":"<<std::quoted(e.api)<<",\"args\":[";for(unsigned j=0;j<4;++j){if(j)o<<',';o<<e.args[j];}o<<"]}";}
        return o.str()+"]}";
    }
};
}
