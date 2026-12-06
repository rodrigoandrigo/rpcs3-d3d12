#pragma once
#include <d3d12.h>
#include <wrl/client.h>
#include <memory>
#include <array>
namespace d3d12
{
struct smaa_tables
{
    Microsoft::WRL::ComPtr<ID3D12Resource> area,search,area_upload,search_upload;
};
struct smaa_pipelines
{
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    std::array<Microsoft::WRL::ComPtr<ID3D12PipelineState>,3> pipelines;
    std::shared_ptr<smaa_tables> tables;
};
struct smaa_output
{
    Microsoft::WRL::ComPtr<ID3D12Resource> source,edges,weights,image;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> srv,rtv;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    std::array<Microsoft::WRL::ComPtr<ID3D12PipelineState>,3> pipelines;
    std::shared_ptr<smaa_tables> tables;
};
std::shared_ptr<smaa_output> run_smaa(ID3D12Device* device,ID3D12GraphicsCommandList* commands,
    ID3D12Resource* source,D3D12_RESOURCE_STATES source_state,smaa_pipelines& cache);
}
