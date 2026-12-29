#pragma once
#include "D3D12TransferCompute.h"
#include "D3D12TileDma.h"

namespace d3d12
{
    inline std::atomic<uint64_t> resident_gather_records{};

    // Immutable guest snapshot: only its raw physical input crosses the CPU/GPU boundary.
    // The dense result is consumed on the same graphics list, without submission or wait.
    struct resident_tile_gather
    {
        Microsoft::WRL::ComPtr<ID3D12Resource> upload, packed;
        tile_dma_layout layout;
        bool recorded = false;
    };

    inline std::shared_ptr<resident_tile_gather> prepare_resident_tile_gather(
        ID3D12Device* device, std::span<const std::byte> physical, const tile_dma_layout& layout)
    {
        validate_tile_dma(layout);
        if(physical.size()!=layout.physical_bytes)
            throw std::invalid_argument("Resident gather snapshot size mismatch");
        auto work=std::make_shared<resident_tile_gather>();work->layout=layout;
        D3D12_RESOURCE_DESC d{};d.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width=(physical.size()+3)&~UINT64(3);d.Height=1;d.DepthOrArraySize=d.MipLevels=1;
        d.SampleDesc.Count=1;d.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_UPLOAD;
        transfer_check(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&d,D3D12_RESOURCE_STATE_GENERIC_READ,nullptr,IID_PPV_ARGS(&work->upload)));
        void* mapped=nullptr;D3D12_RANGE no_read{};transfer_check(work->upload->Map(0,&no_read,&mapped));
        std::memcpy(mapped,physical.data(),physical.size());
        std::memset(static_cast<std::byte*>(mapped)+physical.size(),0,size_t(d.Width)-physical.size());
        const D3D12_RANGE written{0,size_t(d.Width)};work->upload->Unmap(0,&written);
        transfer_cpu_upload_bytes+=physical.size();
        heap.Type=D3D12_HEAP_TYPE_DEFAULT;d.Width=(layout.packed_bytes+3)&~UINT64(3);
        transfer_check(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&d,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&work->packed)));
        return work;
    }

    inline void record_resident_tile_gather(ID3D12GraphicsCommandList* cmd,resident_tile_gather& work)
    {
        if(work.recorded)throw std::invalid_argument("Resident gather already recorded");
        for(const auto& run:work.layout.runs)
            cmd->CopyBufferRegion(work.packed.Get(),run.packed,work.upload.Get(),run.physical,run.length);
        D3D12_RESOURCE_BARRIER b{};b.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition={work.packed.Get(),0,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        barriers::record(cmd,1,&b);work.recorded=true;++resident_gather_records;
    }
}
