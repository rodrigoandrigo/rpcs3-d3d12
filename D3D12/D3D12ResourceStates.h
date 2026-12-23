#pragma once
#include <d3d12.h>
#include "D3D12RuntimeStatus.h"
#include "D3D12FormatContract.h"
#include <wrl/client.h>
#include <array>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <iomanip>
#include <sstream>
#include <unordered_map>
#include <vector>
#include <stdexcept>
namespace d3d12::barriers
{
inline constexpr GUID tag{0x8a8a46d1,0xce14,0x43fb,{0x92,0x31,0x62,0x81,0xd4,0x65,0xaa,0x71}};
inline constexpr UINT unknown=~UINT{0};
struct resource
{
    Microsoft::WRL::ComPtr<ID3D12Resource> owner;
    std::vector<UINT> states;
    // Only splits begun in this recording are known. An END from a
    // different list remains unverified until a queue-level ledger exists.
    struct split { UINT first, end, selector, before, after; };
    std::vector<split> local_splits;
    DXGI_FORMAT format=DXGI_FORMAT_UNKNOWN;
    D3D12_RESOURCE_DESC desc{};
    D3D12_HEAP_TYPE heap=D3D12_HEAP_TYPE_DEFAULT;
};
class recording final : public IUnknown
{
    std::atomic<ULONG> references{1};
public:
    struct event {std::uintptr_t object;UINT format,subresource,requested,effective,after;bool known,skipped;};
    std::unordered_map<ID3D12Resource*,resource> resources;
    std::array<event,128> history{};
    std::uint64_t count=0,corrected=0,skipped=0,rejected=0;
    struct split_event { ID3D12Resource* owner; resource::split transition; bool begin; };
    std::vector<split_event> split_events;
    std::uint64_t split_begins=0,split_local_ends=0,split_unverified_ends=0;
    bool invalid_recording=false;
    bool opaque_state=false;
    std::string error;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id,void** out) override
    {if(!out)return E_POINTER;*out=nullptr;if(id!=__uuidof(IUnknown))return E_NOINTERFACE;*out=this;AddRef();return S_OK;}
    ULONG STDMETHODCALLTYPE AddRef() override{return ++references;}
    ULONG STDMETHODCALLTYPE Release() override{const auto n=--references;if(!n)delete this;return n;}
    void note(event e){history[count++%history.size()]=e;corrected+=e.known&&e.requested!=e.effective;skipped+=e.skipped;}
    resource& get(ID3D12Resource* object)
    {
        auto [it,fresh]=resources.try_emplace(object);
        if(fresh)
        {
            auto& value=it->second;value.owner=object;const auto desc=object->GetDesc();value.desc=desc;value.format=desc.Format;
            D3D12_HEAP_PROPERTIES heap{};D3D12_HEAP_FLAGS flags{};if(SUCCEEDED(object->GetHeapProperties(&heap,&flags)))value.heap=heap.Type;
            UINT planes=(desc.Format==DXGI_FORMAT_R24G8_TYPELESS||desc.Format==DXGI_FORMAT_D24_UNORM_S8_UINT||desc.Format==DXGI_FORMAT_R32G8X24_TYPELESS||desc.Format==DXGI_FORMAT_D32_FLOAT_S8X24_UINT)?2u:1u;Microsoft::WRL::ComPtr<ID3D12Device> device;
            if(SUCCEEDED(object->GetDevice(IID_PPV_ARGS(&device))))
            {D3D12_FEATURE_DATA_FORMAT_INFO info{desc.Format,0};if(SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO,&info,sizeof(info)))&&info.PlaneCount)planes=info.PlaneCount;}
            const UINT layers=desc.Dimension==D3D12_RESOURCE_DIMENSION_TEXTURE3D?1:desc.DepthOrArraySize;
            value.states.resize(std::max<UINT>(1,desc.MipLevels)*std::max<UINT>(1,layers)*planes,unknown);
        }
        return it->second;
    }
};
inline Microsoft::WRL::ComPtr<recording> find(ID3D12GraphicsCommandList* commands)
{
    Microsoft::WRL::ComPtr<recording> state;
    UINT size=sizeof(recording*);recording* found=nullptr;
    if(commands&&SUCCEEDED(commands->GetPrivateData(tag,&size,&found))&&found)
        state.Attach(found);
    return state;
}
inline bool valid_to_submit(ID3D12GraphicsCommandList* commands)
{
    const auto state=find(commands);
    return commands&&(!state||!state->invalid_recording);
}
inline Microsoft::WRL::ComPtr<recording> get(ID3D12GraphicsCommandList* commands)
{
    if(auto state=find(commands))
        return state;
    Microsoft::WRL::ComPtr<recording> state;
    state.Attach(new recording);
    if(FAILED(commands->SetPrivateDataInterface(tag,state.Get())))state.Reset();
    return state;
}
// Reset only after the caller's normal fence/lifetime condition is satisfied.
inline void reset(ID3D12GraphicsCommandList* commands){commands->SetPrivateDataInterface(tag,nullptr);}
// External SDK command recording is opaque; do not infer states across it.
inline void forget(ID3D12GraphicsCommandList* commands)
{
    if(auto state=get(commands))
    {
        state->opaque_state=true;
        for(auto& pair:state->resources)
        {
            std::fill(pair.second.states.begin(),pair.second.states.end(),unknown);
            pair.second.local_splits.clear(); // Opaque recording may complete one.
        }
    }
}
inline void validate_state(const resource& r,UINT state)
{
    // Exclusive writes cannot be combined with any read or other write state.
    constexpr UINT writes=D3D12_RESOURCE_STATE_RENDER_TARGET|D3D12_RESOURCE_STATE_UNORDERED_ACCESS|
        D3D12_RESOURCE_STATE_DEPTH_WRITE|D3D12_RESOURCE_STATE_STREAM_OUT|D3D12_RESOURCE_STATE_COPY_DEST|D3D12_RESOURCE_STATE_RESOLVE_DEST;
    const UINT write=state&writes;
    auto reject=[&](const char* reason){throw std::runtime_error(std::string("D3D12 barrier rejected before recording: ")+reason+
        "; format="+std::to_string(UINT(r.format))+" state="+std::to_string(state));};
    if(write&&(state!=write||(write&(write-1))))reject("mixed write/read states");
    if((state&D3D12_RESOURCE_STATE_RENDER_TARGET)&&!(r.desc.Flags&D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET))reject("render-target flag absent");
    if((state&(D3D12_RESOURCE_STATE_DEPTH_WRITE|D3D12_RESOURCE_STATE_DEPTH_READ))&&!(r.desc.Flags&D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))reject("depth-stencil flag absent");
    if((state&D3D12_RESOURCE_STATE_UNORDERED_ACCESS)&&!(r.desc.Flags&D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))reject("UAV flag absent");
    if((state&(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE|D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE))&&(r.desc.Flags&D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE))reject("shader resource explicitly denied");

}
inline void record_impl(ID3D12GraphicsCommandList* commands,UINT count,const D3D12_RESOURCE_BARRIER* input)
{
    if(count&&!input)throw std::runtime_error("D3D12 barrier rejected before recording: null barrier array");
    auto state=get(commands);if(!state){commands->ResourceBarrier(count,input);return;}
    if(state->invalid_recording)
        throw std::runtime_error("D3D12 barrier rejected: discard the list after failed preflight");
    std::vector<D3D12_RESOURCE_BARRIER> output;output.reserve(count);
    for(UINT n=0;n<count;++n)
    {
        auto b=input[n];
        if(b.Type!=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION&&b.Type!=D3D12_RESOURCE_BARRIER_TYPE_ALIASING&&b.Type!=D3D12_RESOURCE_BARRIER_TYPE_UAV)
            throw std::runtime_error("D3D12 barrier rejected before recording: unknown barrier type");
        if(b.Type==D3D12_RESOURCE_BARRIER_TYPE_TRANSITION&&!b.Transition.pResource)
            throw std::runtime_error("D3D12 barrier rejected before recording: null transition resource");
        if(b.Type!=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION&&b.Flags!=D3D12_RESOURCE_BARRIER_FLAG_NONE)
            throw std::runtime_error("D3D12 barrier rejected before recording: split flags on UAV/alias barrier");
        if(b.Type!=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION)
        {
            if(b.Type==D3D12_RESOURCE_BARRIER_TYPE_ALIASING)
            {
                for(auto* object : {b.Aliasing.pResourceBefore, b.Aliasing.pResourceAfter})
                {
                    if(!object)
                        continue;
                    auto& tracked=state->get(object);
                    if(!tracked.local_splits.empty())
                        throw std::runtime_error("D3D12 alias barrier overlaps a pending local split");
                    std::fill(tracked.states.begin(),tracked.states.end(),unknown);
                }
                if(!b.Aliasing.pResourceBefore||!b.Aliasing.pResourceAfter)
                {
                    for(const auto& entry:state->resources)
                        if(!entry.second.local_splits.empty())
                            throw std::runtime_error("D3D12 global alias barrier overlaps a pending local split");
                    forget(commands); // Global alias scope cannot retain state provenance.
                }
            }
            else if(b.UAV.pResource)
            {
                const auto found=state->resources.find(b.UAV.pResource);
                if(found!=state->resources.end()&&!found->second.local_splits.empty())
                    throw std::runtime_error("D3D12 UAV barrier overlaps a pending local split");
            }
            output.push_back(b);
            continue;
        }
        auto& r=state->get(b.Transition.pResource);
        const UINT first=b.Transition.Subresource==D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES?0:b.Transition.Subresource;
        const UINT end=b.Transition.Subresource==D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES?static_cast<UINT>(r.states.size()):first+1;
        if(first>=r.states.size()||end>r.states.size()||end<=first)throw std::runtime_error("D3D12 barrier rejected before recording: subresource outside resource mip/layer/plane count");
        const auto requested=static_cast<UINT>(b.Transition.StateBefore);UINT after=static_cast<UINT>(b.Transition.StateAfter);
        const auto heap_policy = d3d12::format_contract::state_policy(r.heap);
        using heap_state_policy = d3d12::format_contract::heap_state_policy;
        if(heap_policy==heap_state_policy::fixed_upload)
        {
            if(after&~UINT(D3D12_RESOURCE_STATE_GENERIC_READ))throw std::runtime_error("D3D12 upload heap cannot transition to a write state");
            after=D3D12_RESOURCE_STATE_GENERIC_READ;std::fill(r.states.begin(),r.states.end(),after);
        }
        if(heap_policy==heap_state_policy::fixed_readback)
        {
            if(after!=D3D12_RESOURCE_STATE_COPY_DEST)throw std::runtime_error("D3D12 readback heap must remain COPY_DEST");
            std::fill(r.states.begin(),r.states.end(),after);
        }
        b.Transition.StateAfter=static_cast<D3D12_RESOURCE_STATES>(after);validate_state(r,after);
        const auto local = std::find_if(r.local_splits.begin(), r.local_splits.end(),
            [&](const resource::split& split) { return first < split.end && split.first < end; });
        if(b.Flags!=D3D12_RESOURCE_BARRIER_FLAG_NONE)
        {
            if(b.Flags!=D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY&&b.Flags!=D3D12_RESOURCE_BARRIER_FLAG_END_ONLY)
                throw std::runtime_error("D3D12 barrier rejected before recording: invalid split flags");
            if(heap_policy==heap_state_policy::fixed_upload||heap_policy==heap_state_policy::fixed_readback)
                throw std::runtime_error("D3D12 immutable heap cannot use a split transition");
            if(requested==after)
                throw std::runtime_error("D3D12 split transition has identical before/after states");
            validate_state(r,requested);
            if(b.Flags==D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY)
            {
                if(local!=r.local_splits.end())
                    throw std::runtime_error("D3D12 split BEGIN overlaps a pending local split");
                for(UINT i=first;i<end;++i)
                    if(r.states[i]!=unknown&&r.states[i]!=requested)
                        throw std::runtime_error("D3D12 split BEGIN does not match recorded before-state");
                r.local_splits.push_back({first,end,b.Transition.Subresource,requested,after});
                std::fill(r.states.begin()+first,r.states.begin()+end,unknown);
                ++state->split_begins;
            }
            else if(local!=r.local_splits.end())
            {
                if(local->selector!=b.Transition.Subresource||local->before!=requested||local->after!=after)
                    throw std::runtime_error("D3D12 split END does not match its local BEGIN");
                r.local_splits.erase(local);
                std::fill(r.states.begin()+first,r.states.begin()+end,after);
                ++state->split_local_ends;
            }
            else
            {
                // Don't invent a state or BEGIN across lists/queues.
                std::fill(r.states.begin()+first,r.states.begin()+end,unknown);
                ++state->split_unverified_ends;
            }
            state->split_events.push_back({b.Transition.pResource,
                {first,end,b.Transition.Subresource,requested,after},b.Flags==D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY});
            output.push_back(b);
            continue;
        }
        if(local!=r.local_splits.end())
            throw std::runtime_error("D3D12 transition overlaps a pending local split");
        UINT same=unknown;bool uniform=true;
        for(UINT i=first;i<end;++i){const UINT current=r.states[i]==unknown?requested:r.states[i];if(i==first)same=current;else uniform&=same==current;}
        auto emit=[&](UINT sub,UINT current,bool known)
        {
            validate_state(r,current);
            const bool redundant=current==after;
            state->note({reinterpret_cast<std::uintptr_t>(b.Transition.pResource),static_cast<UINT>(r.format),sub,requested,current,after,known,redundant});
            if(redundant)
            {if(after==D3D12_RESOURCE_STATE_UNORDERED_ACCESS){D3D12_RESOURCE_BARRIER u{};u.Type=D3D12_RESOURCE_BARRIER_TYPE_UAV;u.UAV.pResource=b.Transition.pResource;output.push_back(u);}return;}
            auto actual=b;actual.Transition.Subresource=sub;actual.Transition.StateBefore=static_cast<D3D12_RESOURCE_STATES>(current);output.push_back(actual);
        };
        if(uniform){bool known=false;for(UINT i=first;i<end;++i)known|=r.states[i]!=unknown;emit(b.Transition.Subresource,same,known);}
        else for(UINT i=first;i<end;++i)emit(i,r.states[i]==unknown?requested:r.states[i],r.states[i]!=unknown);
        for(UINT i=first;i<end;++i)r.states[i]=after;
    }
    if(!output.empty())commands->ResourceBarrier(static_cast<UINT>(output.size()),output.data());
}
inline std::string json(ID3D12GraphicsCommandList* commands)
{
    auto state=get(commands);if(!state)return "{\"supported\":false}";
    std::ostringstream out;out<<"{\"supported\":true,\"scope\":\"recording_list\",\"transitions\":"<<state->count<<",\"corrected\":"<<state->corrected<<",\"redundant\":"<<state->skipped<<",\"resources\":"<<state->resources.size()<<",";
    out<<"\"split_begins\":"<<state->split_begins<<",\"split_local_ends\":"<<state->split_local_ends
        <<",\"split_unverified_ends\":"<<state->split_unverified_ends
        <<",\"invalid_recording\":"<<(state->invalid_recording?"true":"false")<<',';
    out<<"\"rejected\":"<<state->rejected<<",\"validation_error\":"<<std::quoted(state->error)<<",\"history\":[";
    const auto first=state->count>state->history.size()?state->count-state->history.size():0;
    for(auto i=first;i<state->count;++i){const auto& e=state->history[i%state->history.size()];if(i!=first)out<<',';out<<"{\"resource\":"<<e.object<<",\"format\":"<<e.format<<",\"subresource\":"<<e.subresource<<",\"requested_before\":"<<e.requested<<",\"effective_before\":"<<e.effective<<",\"after\":"<<e.after<<",\"known_before\":"<<(e.known?"true":"false")<<",\"skipped\":"<<(e.skipped?"true":"false")<<'}';}
    return out.str()+"]}";
}
inline void record(ID3D12GraphicsCommandList* commands,UINT count,const D3D12_RESOURCE_BARRIER* input)
{
    try{record_impl(commands,count,input);}
    catch(const std::runtime_error& error)
    {
        if(auto state=get(commands)){++state->rejected;state->invalid_recording=true;state->error=error.what();}
        runtime::publish_resource_trace(json(commands));runtime::last_operation="ResourceBarrier.preflight";
        throw;
    }
}
inline void record(const Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList>& commands,UINT count,const D3D12_RESOURCE_BARRIER* input) {record(commands.Get(),count,input);}

}
