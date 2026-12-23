#include "D3D12ResourceStates.h"
#include "D3D12UwpPresentation.h"
#include "Emu/RSX/Core/RSXFrameProfileCounters.h"
#include "D3D12RuntimeStatus.h"
#include "d3dx12.h"
#include <winrt/base.h>
#include <stdexcept>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <deque>
#include <array>
#include <memory>
#include <exception>
#include <algorithm>

using Microsoft::WRL::ComPtr;

namespace d3d12
{
std::pair<ComPtr<ID3D12Device>, ComPtr<ID3D12CommandQueue>> create_uwp_device()
{
    ComPtr<ID3D12Device> device;
    winrt::check_hresult(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.GetAddressOf())));
    const D3D12_COMMAND_QUEUE_DESC desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
    ComPtr<ID3D12CommandQueue> queue;
    winrt::check_hresult(device->CreateCommandQueue(&desc, IID_PPV_ARGS(queue.GetAddressOf())));
    return {std::move(device), std::move(queue)};
}

namespace
{
struct readback_context
{
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Resource> staging;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> commands;
    ComPtr<ID3D12Fence> fence;
    winrt::handle event;
    UINT64 capacity = 0, serial = 0, total_bytes = 0;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT width = 0, rows = 0;
    ComPtr<ID3D12Resource> source;
    void prepare(ID3D12Device* owner, ID3D12CommandQueue* producer, UINT64 bytes)
    {
        if (device.Get() != owner || queue.Get() != producer)
        {
            staging.Reset(); commands.Reset(); allocator.Reset(); fence.Reset(); event.close();
            device = owner; queue = producer; capacity = serial = 0;
            winrt::check_hresult(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.GetAddressOf())));
            winrt::check_hresult(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(commands.GetAddressOf())));
            winrt::check_hresult(commands->Close());
            winrt::check_hresult(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())));
            event.attach(CreateEventExW(nullptr, nullptr, 0, EVENT_MODIFY_STATE | SYNCHRONIZE));
            if (!event) winrt::throw_last_error();
        }
        // Every previous call waited for this queue's fence before returning.
        // Reusing this allocator and staging allocation cannot race GPU writes.
        if (capacity < bytes)
        {
            staging.Reset();
            const CD3DX12_HEAP_PROPERTIES heap(D3D12_HEAP_TYPE_READBACK);
            const auto buffer = CD3DX12_RESOURCE_DESC::Buffer(bytes);
            winrt::check_hresult(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(staging.GetAddressOf())));
            capacity = bytes;
        }
        winrt::check_hresult(allocator->Reset());
        winrt::check_hresult(commands->Reset(allocator.Get(), nullptr));
        d3d12::barriers::reset(commands.Get());
    }
};
}

namespace
{
void submit_readback(readback_context& context, ID3D12Device* device, ID3D12CommandQueue* queue, ID3D12Resource* image)
{
    const auto desc = image->GetDesc();
    if (desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM) throw std::invalid_argument("UWP presentation requires SDR RGBA8");
    UINT64 row_bytes = 0;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT rows = 0;
    UINT64 bytes = 0;
    device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, &rows, &row_bytes, &bytes);
    context.prepare(device, queue, bytes);
    context.footprint = footprint; context.rows = rows;
    context.width = static_cast<UINT>(desc.Width); context.total_bytes = bytes;
    context.source = image; // The queued copy owns its source until completion.
    auto* commands = context.commands.Get();
    auto transition = CD3DX12_RESOURCE_BARRIER::Transition(image, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
    d3d12::barriers::record(commands,1, &transition);
    const CD3DX12_TEXTURE_COPY_LOCATION source(image, 0), destination(context.staging.Get(), footprint);
    commands->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    transition = CD3DX12_RESOURCE_BARRIER::Transition(image, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    d3d12::barriers::record(commands,1, &transition);
    winrt::check_hresult(commands->Close());
    ID3D12CommandList* lists[]{commands};
    {
        rsx::frame_profile::scope operation(rsx::frame_profile::metric::d3d12_uwp_publish_submit);
        queue->ExecuteCommandLists(1, lists);
    }
    winrt::check_hresult(queue->Signal(context.fence.Get(), ++context.serial));
}

void wait_readback(readback_context& context)
{
    if (context.fence->GetCompletedValue() < context.serial)
        winrt::check_hresult(context.fence->SetEventOnCompletion(context.serial, context.event.get()));
    while (context.fence->GetCompletedValue() < context.serial)
    {
        if (WaitForSingleObjectEx(context.event.get(), 1000, FALSE) == WAIT_FAILED) winrt::throw_last_error();
        winrt::check_hresult(context.device->GetDeviceRemovedReason());
    }
    winrt::check_hresult(context.device->GetDeviceRemovedReason());
}

cpu_frame collect_readback(readback_context& context, std::vector<std::uint8_t> pixels = {})
{
    runtime::operation reading(runtime::stage::readback);
    wait_readback(context);
    void* mapped = nullptr;
    const CD3DX12_RANGE read_range(0, context.total_bytes);
    winrt::check_hresult(context.staging->Map(0, &read_range, &mapped));
    const auto width = context.width, rows = context.rows;
    pixels.resize(std::size_t(width) * rows * 4);
    for (UINT y = 0; y < rows; ++y)
    {
        const auto* src = static_cast<const std::uint8_t*>(mapped) + context.footprint.Offset + std::size_t(y) * context.footprint.Footprint.RowPitch;
        auto* dst = pixels.data() + std::size_t(y) * width * 4;
        for (UINT x = 0; x < width; ++x)
        {
            dst[x * 4] = src[x * 4 + 2]; dst[x * 4 + 1] = src[x * 4 + 1];
            dst[x * 4 + 2] = src[x * 4]; dst[x * 4 + 3] = src[x * 4 + 3];
        }
    }
    const CD3DX12_RANGE written(0, 0); context.staging->Unmap(0, &written);
    context.source.Reset();
    return {std::move(pixels), width, rows};
}
struct readback_pipeline
{
    readback_context slots[2];
    unsigned next = 0;
    std::optional<unsigned> pending;
};
readback_pipeline& pipeline()
{
    static thread_local readback_pipeline value;
    return value;
}
}

cpu_frame readback_uwp_frame(ID3D12Device* device, ID3D12CommandQueue* queue, ID3D12Resource* image)
{
    static thread_local readback_context context;
    submit_readback(context, device, queue, image);
    return collect_readback(context);
}

std::optional<cpu_frame> pipeline_uwp_frame(ID3D12Device* device, ID3D12CommandQueue* queue, ID3D12Resource* image)
{
    auto& state = pipeline();
    std::optional<cpu_frame> ready;
    // Cross-queue/device changes must first retire the previous producer.
    if (state.pending && (state.slots[*state.pending].queue.Get() != queue || state.slots[*state.pending].device.Get() != device))
    {
        ready = collect_readback(state.slots[*state.pending]);
        state.pending.reset();
    }
    submit_readback(state.slots[state.next], device, queue, image);
    if (state.pending) ready = collect_readback(state.slots[*state.pending]);
    state.pending = state.next; state.next ^= 1;
    return ready;
}

std::optional<cpu_frame> drain_uwp_frames()
{
    auto& state = pipeline();
    if (!state.pending) return {};
    auto result = collect_readback(state.slots[*state.pending]);
    state.pending.reset();
    return result;
}
namespace
{
class frame_worker
{
    struct slot { readback_context copy; bool free = true; std::function<void(cpu_frame&&)> consume; };
    std::array<slot, 3> slots;
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<unsigned> pending;
    bool closing = false;
    std::exception_ptr failure;
    std::thread worker;
    void run() noexcept
    {
        try
        {
            std::vector<std::uint8_t> recycled;
            for (;;)
            {
                unsigned index;
                {
                    std::unique_lock lock(mutex);
                    changed.wait(lock,[&]{return closing || !pending.empty();});
                    if (pending.empty()) return;
                    index = pending.front(); pending.pop_front();
                }
                auto frame = collect_readback(slots[index].copy, std::move(recycled));
                auto consume=std::move(slots[index].consume);
                consume(std::move(frame));
                recycled = std::move(frame.pixels);
                {
                    std::lock_guard lock(mutex); slots[index].free = true;
                }
                changed.notify_all();
            }
        }
        catch (...)
        {
            {std::lock_guard lock(mutex); failure = std::current_exception(); closing = true;}
            changed.notify_all();
        }
    }
public:
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    explicit frame_worker(ID3D12Device* d, ID3D12CommandQueue* q)
        : device(d), queue(q) {worker=std::thread([this]{run();});}
    ~frame_worker() {try {finish();} catch (...) {}}
    void enqueue(ID3D12Device* device, ID3D12CommandQueue* queue, ID3D12Resource* image, std::function<void(cpu_frame&&)> consume)
    {
        unsigned index = 0;
        {
            std::unique_lock lock(mutex);
            changed.wait(lock,[&]
            {
                if (closing) return true;
                for (unsigned i=0; i<slots.size(); ++i) if (slots[i].free) {index=i; return true;}
                return false;
            });
            if (failure) std::rethrow_exception(failure);
            if (closing) throw std::runtime_error("Readback worker is closed");
            slots[index].free = false;
            slots[index].consume = std::move(consume);
        }
        // Producer-only recording preserves ordering with guest rendering.
        try {submit_readback(slots[index].copy, device, queue, image);}
        catch (...)
        {
            {std::lock_guard lock(mutex); closing=true;}
            changed.notify_all(); throw;
        }
        {
            std::lock_guard lock(mutex);
            if (!closing) {pending.push_back(index); changed.notify_all(); return;}
        }
        wait_readback(slots[index].copy);
        std::lock_guard lock(mutex);
        if (failure) std::rethrow_exception(failure);
        throw std::runtime_error("Readback worker closed during submission");
    }
    void finish()
    {
        {std::lock_guard lock(mutex); closing=true;}
        changed.notify_all();
        if (worker.joinable()) worker.join();
        // On CPU-side failures, queued healthy-device copies still own GPU work.
        // Retire their fences before releasing any staging/source/allocator.
        for (auto& slot : slots)
            if (slot.copy.fence && slot.copy.serial)
                try {wait_readback(slot.copy);} catch (...) {if (!failure) failure=std::current_exception();}
        if (failure) std::rethrow_exception(failure);
    }
};
struct worker_registry
{
    std::mutex mutex;
    std::vector<std::shared_ptr<frame_worker>> workers;
};
worker_registry& registry() {static worker_registry value; return value;}
// TLS destruction runs under the Windows loader lock. It must never join a
// thread (even a finished thread needs that lock to complete its TLS cleanup).
// The backend owns retirement via its queue; TLS only remembers a weak lease.
std::weak_ptr<frame_worker>& async_state() {static thread_local std::weak_ptr<frame_worker> value; return value;}
void retire(const std::shared_ptr<frame_worker>& worker)
{
    if (!worker) return;
    auto& all=registry();
    {std::lock_guard lock(all.mutex); std::erase(all.workers, worker);}
    worker->finish();
}
}

void enqueue_uwp_frame(ID3D12Device* device, ID3D12CommandQueue* queue, ID3D12Resource* image,
    std::function<void(cpu_frame&&)> consume)
{
    auto& lease = async_state();
    auto worker = lease.lock();
    if (worker && (worker->device.Get()!=device || worker->queue.Get()!=queue))
    {lease.reset(); retire(worker); worker.reset();}
    if (!worker)
    {
        worker=std::make_shared<frame_worker>(device,queue);
        auto& all=registry();
        {std::lock_guard lock(all.mutex); all.workers.push_back(worker);}
        lease=worker;
    }
    worker->enqueue(device,queue,image,std::move(consume));
}

void finish_uwp_frames()
{
    auto& lease=async_state();
    auto worker=lease.lock(); lease.reset();
    retire(worker);
}

void finish_uwp_frames(ID3D12Device* device, ID3D12CommandQueue* queue)
{
    std::vector<std::shared_ptr<frame_worker>> retired;
    auto& all=registry();
    {
        std::lock_guard lock(all.mutex);
        for (auto it=all.workers.begin(); it!=all.workers.end();)
            if ((*it)->device.Get()==device && (*it)->queue.Get()==queue)
            {retired.push_back(std::move(*it)); it=all.workers.erase(it);}
            else ++it;
    }
    std::exception_ptr failure;
    for (auto& worker:retired) try {worker->finish();} catch (...) {if (!failure) failure=std::current_exception();}
    if (failure) std::rethrow_exception(failure);
}

}
