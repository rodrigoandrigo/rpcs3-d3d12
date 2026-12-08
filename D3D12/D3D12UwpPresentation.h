#pragma once

#include <d3d12.h>
#include <wrl/client.h>
#include <utility>

#include <cstdint>
#include <vector>
#include <optional>
#include <functional>

namespace d3d12
{
std::pair<Microsoft::WRL::ComPtr<ID3D12Device>, Microsoft::WRL::ComPtr<ID3D12CommandQueue>> create_uwp_device();
struct cpu_frame
{
    std::vector<std::uint8_t> pixels;
    std::uint32_t width, height;
};
cpu_frame readback_uwp_frame(ID3D12Device* device, ID3D12CommandQueue* queue, ID3D12Resource* image);
// A bounded one-frame pipeline: no drops; return the previous completed copy.
std::optional<cpu_frame> pipeline_uwp_frame(ID3D12Device*, ID3D12CommandQueue*, ID3D12Resource*);
std::optional<cpu_frame> drain_uwp_frames();
// Three fence-owned slots, FIFO delivery, bounded producer backpressure.
void enqueue_uwp_frame(ID3D12Device*, ID3D12CommandQueue*, ID3D12Resource*, std::function<void(cpu_frame&&)>);
void finish_uwp_frames();
// May be called by the owner after its producer thread has stopped, including
// emergency exit. Drain before releasing the consumer or its frame storage.
void finish_uwp_frames(ID3D12Device*, ID3D12CommandQueue*);

}
