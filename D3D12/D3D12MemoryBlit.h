#pragma once
#include "D3D12ResourceStates.h"
#include "D3D12TransferCompute.h"
#include "D3D12TileDma.h"
#include "../Common/tiled_dma_address.h"
#include <span>
#include <vector>
#include <bit>
namespace d3d12 {
struct memory_blit_config {
 UINT sw=0,sh=0,spitch=0,sbpp=0,dw=0,dh=0,dbpp=0,cx=0,cy=0,cw=0,ch=0,flags=0;
 UINT sbase=0,dbase=0,dpitch=0,output_bytes=0,source_bytes=0,swizzle_w=0,swizzle_h=0,padding=0;
 rsx::detiler_config source_tile{};UINT source_padding[3]{};rsx::detiler_config destination_tile{};UINT destination_padding[3]{};
};
static_assert(sizeof(memory_blit_config)==52*sizeof(UINT));
enum memory_blit_flags : UINT { blit_resample=1,blit_linear=2,blit_flip_x=4,blit_flip_y=8,blit_swizzled=16,blit_source_tile=32,blit_destination_tile=64 };
inline UINT memory_blit_morton(UINT x,UINT y,UINT w,UINT h){UINT a=0,bit=0;while(w>1||h>1){if(w>1){a|=(x&1)<<bit++;x>>=1;w>>=1;}if(h>1){a|=(y&1)<<bit++;y>>=1;h>>=1;}}return a;}
inline UINT memory_blit_address(const memory_blit_config& c,bool source,UINT x,UINT y){
 if(source){if(c.flags&blit_source_tile){auto tile=c.source_tile;tile.tile_address_offset+=y*c.spitch+x*c.sbpp;return rsx::tiled_dma_address(0,0,tile)-tile.tile_base_address;}return c.sbase+y*c.spitch+x*c.sbpp;}
 UINT offset=(c.flags&blit_swizzled)?memory_blit_morton(x,y,c.swizzle_w,c.swizzle_h)*c.dbpp:y*c.dpitch+x*c.dbpp;
 if(c.flags&blit_destination_tile){auto tile=c.destination_tile;tile.tile_address_offset+=offset;return rsx::tiled_dma_address(0,0,tile)-tile.tile_base_address;}
 return c.dbase+offset;
}
inline void validate_memory_blit(const memory_blit_config& c){
 if(!c.sw||!c.sh||!c.dw||!c.dh||!c.cw||!c.ch||c.sw>16384||c.sh>16384||c.dw>16384||c.dh>16384||
    c.cw>16384||c.ch>16384||(c.sbpp!=2&&c.sbpp!=4)||(c.dbpp!=2&&c.dbpp!=4)||c.flags&~127u||
    !c.source_bytes||!c.output_bytes||c.source_bytes>512u*1024*1024||c.output_bytes>512u*1024*1024||
    UINT64(c.cx)+c.cw>((c.flags&blit_resample)?c.dw:c.sw)||UINT64(c.cy)+c.ch>((c.flags&blit_resample)?c.dh:c.sh))
  throw std::invalid_argument("Invalid GPU memory blit geometry");
 if((c.flags&blit_swizzled)&&(!std::has_single_bit(c.swizzle_w)||!std::has_single_bit(c.swizzle_h)||c.cw>c.swizzle_w||c.ch>c.swizzle_h))throw std::invalid_argument("Invalid GPU blit Morton extent");
 const auto tile_ok=[](const rsx::detiler_config& t){return t.tile_size&&t.tile_pitch&&!(t.tile_pitch%256)&&t.factor&&t.factor!=3&&UINT64(t.prime)*t.factor==t.tile_pitch/256&&t.num_tiles_per_row==t.tile_pitch/256&&!(t.tile_base_address%65536);};
 if(((c.flags&blit_source_tile)&&!tile_ok(c.source_tile))||((c.flags&blit_destination_tile)&&!tile_ok(c.destination_tile)))throw std::invalid_argument("Invalid GPU blit tile layout");
 const UINT64 sourceEnd=UINT64(c.source_tile.tile_address_offset)+UINT64(c.sh-1)*c.spitch+UINT64(c.sw)*c.sbpp;
 const UINT64 outputEnd=UINT64(c.destination_tile.tile_address_offset)+((c.flags&blit_swizzled)?UINT64(c.swizzle_w)*c.swizzle_h*c.dbpp:UINT64(c.ch-1)*c.dpitch+UINT64(c.cw)*c.dbpp);
 if(((c.flags&blit_source_tile)&&sourceEnd>c.source_tile.tile_size)||((c.flags&blit_destination_tile)&&outputEnd>c.destination_tile.tile_size))throw std::invalid_argument("GPU blit logical tile range outside descriptor");
 // Address-only validation reuses the same permutation; no pixel conversion occurs here.
 for(bool source:{true,false}){
  const UINT w=source?c.sw:c.cw,h=source?c.sh:c.ch,bpp=source?c.sbpp:c.dbpp,bytes=source?c.source_bytes:c.output_bytes;
  if(!(c.flags&(source?blit_source_tile:blit_destination_tile))&&!(c.flags&blit_swizzled&&!source)){
   const UINT base=source?c.sbase:c.dbase,pitch=source?c.spitch:c.dpitch;
   if((h>1&&pitch<UINT64(w)*bpp)||UINT64(base)+UINT64(h-1)*pitch+UINT64(w)*bpp>bytes)throw std::invalid_argument("GPU blit linear range outside snapshot");
  }else{
   std::vector<UINT> addresses;addresses.reserve(size_t(w)*h);
   for(UINT y=0;y<h;y++)for(UINT x=0;x<w;x++){const auto at=memory_blit_address(c,source,x,y);if(at%bpp||UINT64(at)+bpp>bytes)throw std::invalid_argument("GPU blit permuted range outside snapshot");addresses.push_back(at);}
   std::sort(addresses.begin(),addresses.end());if(std::adjacent_find(addresses.begin(),addresses.end())!=addresses.end())throw std::invalid_argument("Aliased GPU blit texels");
  }
 }
}
struct memory_blit_cache {
 Microsoft::WRL::ComPtr<ID3D12Device> device;Microsoft::WRL::ComPtr<ID3D12RootSignature> root;Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
 void init(ID3D12Device* d){if(device.Get()!=d){root.Reset();pso.Reset();device=d;}if(pso)return;
  D3D12_ROOT_PARAMETER p[3]{};p[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_SRV;p[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_UAV;p[2].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;p[2].Constants={0,0,52};
  D3D12_ROOT_SIGNATURE_DESC desc{};desc.NumParameters=3;desc.pParameters=p;Microsoft::WRL::ComPtr<ID3DBlob> blob,error,shader;
  transfer_check(D3D12SerializeRootSignature(&desc,D3D_ROOT_SIGNATURE_VERSION_1,&blob,&error));transfer_check(d->CreateRootSignature(0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(&root)));
#define RSX_BLIT_STRING2(...) #__VA_ARGS__
#define RSX_BLIT_STRING(...) RSX_BLIT_STRING2(__VA_ARGS__)
  const std::string code=std::string("#define uint32_t uint\n#define RSX_TILE_WIDTH 256\n#define RSX_TILE_HEIGHT 64\nstruct detiler_config{")+RSX_BLIT_STRING(RSX_DETILER_CONFIG_FIELDS)+"};uint tiled_dma_address(uint row,uint col,detiler_config conf){"+RSX_BLIT_STRING(RSX_TILED_DMA_ADDRESS_BODY)+R"(
}
ByteAddressBuffer input:register(t0);RWByteAddressBuffer output:register(u0);
cbuffer Config:register(b0){uint sw,sh,spitch,sbpp,dw,dh,dbpp,cx,cy,cw,ch,flags,sbase,dbase,dpitch,outputBytes,sourceBytes,mw,mh,pad;detiler_config st;detiler_config dt;}
uint byteAt(uint at){return (input.Load(at&~3u)>>((at&3)*8))&255;}
uint address(uint x,uint y){if(flags&4)x=sw-1-x;if(flags&8)y=sh-1-y;if(flags&32){detiler_config tile=st;tile.tile_address_offset+=y*spitch+x*sbpp;return tiled_dma_address(0,0,tile)-tile.tile_base_address;}return sbase+y*spitch+x*sbpp;}
float4 pixel(uint x,uint y){uint at=address(x,y);if(sbpp==4)return float4(byteAt(at+1),byteAt(at+2),byteAt(at+3),byteAt(at))/255.0;
 uint v=(byteAt(at)<<8)|byteAt(at+1);return float4((v>>11)/31.0,((v>>5)&63)/63.0,(v&31)/31.0,1);}
uint morton(uint x,uint y){uint a=0,b=0,w=mw,h=mh;while(w>1||h>1){if(w>1){a|=(x&1)<<b++;x>>=1;w>>=1;}if(h>1){a|=(y&1)<<b++;y>>=1;h>>=1;}}return a;}
[numthreads(64,1,1)]void main(uint3 g:SV_GroupID,uint3 t:SV_GroupThreadID){uint i=(g.y*65535+g.x)*64+t.x;if(i>=cw*ch)return;uint x=i%cw,y=i/cw,v=0;
 if(!(flags&1)&&sbpp==dbpp){uint at=address(x+cx,y+cy);v=sbpp==4?byteAt(at)|(byteAt(at+1)<<8)|(byteAt(at+2)<<16)|(byteAt(at+3)<<24):byteAt(at)|(byteAt(at+1)<<8);}
 else{
  precise float2 position=(float2(x+cx,y+cy)+0.5)*float2(sw,sh)/float2(dw,dh)-0.5;
  precise float4 value;
  if(!(flags&1))value=pixel(x+cx,y+cy);
  else if(!(flags&2))value=pixel(((2*(x+cx)+1)*sw)/(2*dw),((2*(y+cy)+1)*sh)/(2*dh));
  else{position=clamp(position,0,float2(sw-1,sh-1));uint2 a=uint2(position),b=min(a+1,uint2(sw-1,sh-1));precise float2 f=position-float2(a);precise float4 top=pixel(a.x,a.y)*(1-f.x)+pixel(b.x,a.y)*f.x;precise float4 bottom=pixel(a.x,b.y)*(1-f.x)+pixel(b.x,b.y)*f.x;value=top*(1-f.y)+bottom*f.y;}
  value=saturate(value);if(dbpp==4){uint4 p=uint4(value*255+0.5);v=p.w|(p.x<<8)|(p.y<<16)|(p.z<<24);}else{uint z=((uint)(value.x*31+0.5)<<11)|((uint)(value.y*63+0.5)<<5)|(uint)(value.z*31+0.5);v=(z>>8)|((z&255)<<8);}
 }
 uint offset=flags&16?morton(x,y)*dbpp:y*dpitch+x*dbpp,at=dbase+offset;
 if(flags&64){detiler_config tile=dt;tile.tile_address_offset+=offset;at=tiled_dma_address(0,0,tile)-tile.tile_base_address;}
 if(dbpp==4&&!(at&3))output.Store(at,v);else if(dbpp==2&&!(at&1)){uint shift=(at&2)*8,unused;output.InterlockedAnd(at&~3u,~(65535u<<shift),unused);output.InterlockedOr(at&~3u,v<<shift,unused);}else{for(uint k=0;k<dbpp;k++){uint offset=at+k,shift=(offset&3)*8,unused;output.InterlockedAnd(offset&~3u,~(255u<<shift),unused);output.InterlockedOr(offset&~3u,((v>>(k*8))&255u)<<shift,unused);}}
})";
#undef RSX_BLIT_STRING
#undef RSX_BLIT_STRING2
  const auto hr=D3DCompile(code.data(),code.size(),"memory-blit",nullptr,nullptr,"main","cs_5_0",D3DCOMPILE_IEEE_STRICTNESS,0,&shader,&error);if(FAILED(hr))throw std::runtime_error(error?static_cast<const char*>(error->GetBufferPointer()):"Memory blit shader failed");
  D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{};pipeline.pRootSignature=root.Get();pipeline.CS={shader->GetBufferPointer(),shader->GetBufferSize()};transfer_check(d->CreateComputePipelineState(&pipeline,IID_PPV_ARGS(&pso)));
 }
};
// Only tightly packed linear writes prove every output byte is replaced.
inline bool memory_blit_overwrites_output(const memory_blit_config& c)
{
 return !(c.flags&(blit_swizzled|blit_destination_tile))&&!c.dbase&&
     UINT64(c.cw)*c.dbpp==c.dpitch&&UINT64(c.dpitch)*c.ch==c.output_bytes;
}
inline std::atomic<uint64_t> memory_blit_upload_bytes{},memory_blit_readback_bytes{},memory_blit_wait_calls{};
struct memory_blit_job
{
 Microsoft::WRL::ComPtr<ID3D12Device> device;
 Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
 Microsoft::WRL::ComPtr<ID3D12Resource> input,old,output,gathered,scattered,read;
 Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc,read_alloc;
 Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> cmd,read_cmd;
 Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
 Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
 Microsoft::WRL::ComPtr<ID3D12Fence> fence;
 UINT bytes=0;UINT64 completion=0;
 HANDLE event=nullptr;
 ID3D12Resource* result() const{return scattered?scattered.Get():output.Get();}
 bool ready() const{return !completion||fence->GetCompletedValue()>=completion||FAILED(device->GetDeviceRemovedReason());}
 void wait(){if(!completion)return;transfer_check(fence->SetEventOnCompletion(completion,event));
  while(!ready()){++memory_blit_wait_calls;if(WaitForSingleObjectEx(event,1000,FALSE)==WAIT_FAILED)transfer_check(HRESULT_FROM_WIN32(GetLastError()));}
  transfer_check(device->GetDeviceRemovedReason());}
 ~memory_blit_job(){if(completion&&!ready()){try{wait();}catch(...){if(SUCCEEDED(device->GetDeviceRemovedReason()))std::terminate();}}if(event)CloseHandle(event);}
 void signal(UINT64 value){completion=value;const auto hr=queue->Signal(fence.Get(),value);
  if(FAILED(hr)&&SUCCEEDED(device->GetDeviceRemovedReason()))std::terminate();transfer_check(hr);}
};
inline std::shared_ptr<memory_blit_job> submit_memory_blit(ID3D12Device* device,ID3D12CommandQueue* queue,memory_blit_cache& cache,
 const memory_blit_config& c,std::span<const std::byte> source,std::span<const std::byte> destination,
 const tile_dma_layout* source_layout=nullptr,const tile_dma_layout* destination_layout=nullptr,ID3D12Resource* resident_source=nullptr){

 validate_memory_blit(c);
 if(source_layout){validate_tile_dma(*source_layout);if(source_layout->packed_bytes!=c.source_bytes)throw std::invalid_argument("GPU tile DMA source payload mismatch");}
 if(destination_layout){validate_tile_dma(*destination_layout);if(destination_layout->packed_bytes!=c.output_bytes)throw std::invalid_argument("GPU tile DMA destination payload mismatch");}
 const UINT read_bytes=destination_layout?destination_layout->physical_bytes:c.output_bytes;
 const bool complete=memory_blit_overwrites_output(c);
 const bool need_previous=destination_layout||!complete;
 if((!resident_source&&source.size()!=(source_layout?source_layout->physical_bytes:c.source_bytes))||(destination.size()!=read_bytes&&(need_previous||!destination.empty())))throw std::invalid_argument("GPU blit snapshot size mismatch");cache.init(device);
 auto job=std::make_shared<memory_blit_job>();job->device=device;job->queue=queue;job->bytes=read_bytes;job->root=cache.root;job->pso=cache.pso;
 auto& input=job->input;auto& old=job->old;auto& output=job->output;auto& gathered=job->gathered;auto& scattered=job->scattered;
 D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_UPLOAD;
 D3D12_RESOURCE_DESC d{};d.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;d.Height=1;d.DepthOrArraySize=d.MipLevels=1;d.SampleDesc.Count=1;d.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
 auto upload=[&](std::span<const std::byte> bytes,auto& resource){d.Width=(bytes.size()+3)&~UINT64(3);transfer_check(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&d,D3D12_RESOURCE_STATE_GENERIC_READ,nullptr,IID_PPV_ARGS(&resource)));void* data;D3D12_RANGE noRead{};transfer_check(resource->Map(0,&noRead,&data));memcpy(data,bytes.data(),bytes.size());memset(static_cast<char*>(data)+bytes.size(),0,size_t(d.Width)-bytes.size());resource->Unmap(0,nullptr);memory_blit_upload_bytes+=bytes.size();};
 if(resident_source){const auto desc=resident_source->GetDesc();Microsoft::WRL::ComPtr<ID3D12Device> owner;transfer_check(resident_source->GetDevice(IID_PPV_ARGS(&owner)));
  if(source_layout||desc.Dimension!=D3D12_RESOURCE_DIMENSION_BUFFER||desc.Width<((c.source_bytes+3)&~UINT64(3))||owner.Get()!=device)throw std::invalid_argument("Invalid resident blit source");input=resident_source;}
 else upload(source,input);
 if(need_previous)upload(destination,old);
 heap.Type=D3D12_HEAP_TYPE_DEFAULT;d.Width=(c.output_bytes+3)&~UINT64(3);d.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;transfer_check(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&d,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&output)));
 if(source_layout){d.Width=(c.source_bytes+3)&~UINT64(3);d.Flags=D3D12_RESOURCE_FLAG_NONE;transfer_check(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&d,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&gathered)));}
 if(destination_layout){d.Width=(read_bytes+3)&~UINT64(3);d.Flags=D3D12_RESOURCE_FLAG_NONE;transfer_check(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&d,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&scattered)));}
 auto& alloc=job->alloc;auto& cmd=job->cmd;
 transfer_check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&alloc)));transfer_check(device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,alloc.Get(),nullptr,IID_PPV_ARGS(&cmd)));barriers::reset(cmd.Get());
 if(source_layout){for(const auto& run:source_layout->runs)cmd->CopyBufferRegion(gathered.Get(),run.packed,input.Get(),run.physical,run.length);
  D3D12_RESOURCE_BARRIER ready{};ready.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;ready.Transition={gathered.Get(),0,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};barriers::record(cmd.Get(),1,&ready);}
 if(destination_layout){if(!complete)for(const auto& run:destination_layout->runs)cmd->CopyBufferRegion(output.Get(),run.packed,old.Get(),run.physical,run.length);
  cmd->CopyBufferRegion(scattered.Get(),0,old.Get(),0,(read_bytes+3)&~UINT64(3));}
 else if(need_previous)cmd->CopyBufferRegion(output.Get(),0,old.Get(),0,(c.output_bytes+3)&~UINT64(3));
 D3D12_RESOURCE_BARRIER b{};b.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;b.Transition={output.Get(),0,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_UNORDERED_ACCESS};barriers::record(cmd.Get(),1,&b);
 cmd->SetComputeRootSignature(cache.root.Get());cmd->SetPipelineState(cache.pso.Get());cmd->SetComputeRootShaderResourceView(0,(gathered?gathered.Get():input.Get())->GetGPUVirtualAddress());cmd->SetComputeRootUnorderedAccessView(1,output->GetGPUVirtualAddress());cmd->SetComputeRoot32BitConstants(2,52,&c,0);
 transfer_check(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&job->fence)));
 job->event=CreateEventExW(nullptr,nullptr,0,EVENT_MODIFY_STATE|SYNCHRONIZE);if(!job->event)transfer_check(HRESULT_FROM_WIN32(GetLastError()));
 transfer_check(job->fence->SetEventOnCompletion(1,job->event));
 UINT groups=(c.cw*c.ch+63)/64;cmd->Dispatch((std::min)(groups,65535u),(groups+65534)/65535,1);b.Transition={output.Get(),0,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_GENERIC_READ};barriers::record(cmd.Get(),1,&b);if(destination_layout){for(const auto& run:destination_layout->runs)cmd->CopyBufferRegion(scattered.Get(),run.physical,output.Get(),run.packed,run.length);
  b.Transition={scattered.Get(),0,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_GENERIC_READ};barriers::record(cmd.Get(),1,&b);}
 transfer_check(cmd->Close());ID3D12CommandList* list=cmd.Get();queue->ExecuteCommandLists(1,&list);job->signal(1);
 return job;
}
inline std::vector<std::byte> readback_memory_blit(memory_blit_job& job)
{
 auto* device=job.device.Get();auto* queue=job.queue.Get();if(job.read)job.wait();const auto completion=job.completion+1;
 D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_READBACK;
 auto desc=job.result()->GetDesc();desc.Flags=D3D12_RESOURCE_FLAG_NONE;
 transfer_check(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&job.read)));
 transfer_check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&job.read_alloc)));
 transfer_check(device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,job.read_alloc.Get(),nullptr,IID_PPV_ARGS(&job.read_cmd)));barriers::reset(job.read_cmd.Get());
 job.read_cmd->CopyBufferRegion(job.read.Get(),0,job.result(),0,(job.bytes+3)&~UINT64(3));transfer_check(job.read_cmd->Close());
 transfer_check(job.fence->SetEventOnCompletion(completion,job.event));ID3D12CommandList* list=job.read_cmd.Get();queue->ExecuteCommandLists(1,&list);job.signal(completion);job.wait();
 void* data;D3D12_RANGE range{0,job.bytes};transfer_check(job.read->Map(0,&range,&data));std::vector<std::byte> result(job.bytes);
 memory_blit_readback_bytes+=job.bytes;memcpy(result.data(),data,result.size());job.read->Unmap(0,nullptr);return result;
}
inline std::vector<std::byte> gpu_memory_blit(ID3D12Device* device,ID3D12CommandQueue* queue,memory_blit_cache& cache,
 const memory_blit_config& c,std::span<const std::byte> source,std::span<const std::byte> destination,
 const tile_dma_layout* source_layout=nullptr,const tile_dma_layout* destination_layout=nullptr)
{
 auto job=submit_memory_blit(device,queue,cache,c,source,destination,source_layout,destination_layout);
 return readback_memory_blit(*job);
}
}
