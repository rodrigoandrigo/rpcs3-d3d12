#pragma once
#include <d3d12.h>
#include <wrl/client.h>
#include <algorithm>
#include <functional>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <cstdint>

namespace d3d12
{
// Growing a DEFAULT buffer does not move already-recorded GPU addresses.
// Callers fill the replacement before use and retain the old resource to its fence.
inline void reserve_buffer(ID3D12Device* device,
    Microsoft::WRL::ComPtr<ID3D12Resource>& buffer, uint64_t bytes,
    D3D12_RESOURCE_STATES initial,
    const std::function<void(Microsoft::WRL::ComPtr<ID3D12Resource>)>& retain)
{
    if (!buffer || !bytes || bytes > UINT32_MAX || !retain)
        throw std::invalid_argument("Invalid GPU buffer growth request");
    auto desc = buffer->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
        throw std::invalid_argument("GPU buffer growth requires a buffer");
    if (bytes <= desc.Width) return;
    desc.Width = (std::max)(bytes, (std::min)(desc.Width * 2, uint64_t(UINT32_MAX)));
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    Microsoft::WRL::ComPtr<ID3D12Resource> next;
    const auto hr = device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE,
        &desc, initial, nullptr, IID_PPV_ARGS(next.GetAddressOf()));
    if (FAILED(hr)) throw std::runtime_error("D3D12 GPU buffer growth HRESULT " + std::to_string(static_cast<unsigned long>(hr)));
    retain(buffer);
    buffer = std::move(next);
}

// A ring generation is an allocation identity, not merely a byte offset.
// Old resources remain immutable and are retained by the caller through its
// producer fence. Unlike a relocated CPU array, GPU addresses cannot be copied
// or patched after command recording (ps3recomp upload/retirement contract).
class streaming_heap
{
    using resource = Microsoft::WRL::ComPtr<ID3D12Resource>;
    ID3D12Device* device = nullptr;
    D3D12_HEAP_TYPE type{};
    D3D12_RESOURCE_STATES state{};
    size_t capacity = 0, put = 0, get = 0;
    uint64_t generation = 0, allocated = 0;
    resource heap;
    ID3D12Resource* mapped_heap = nullptr;
    void* persistent_upload = nullptr;
    void* upload_mapping()
    {
        if (mapped_heap != heap.Get())
        {
            const D3D12_RANGE no_read{0, 0};
            check(heap->Map(0, &no_read, &persistent_upload));
            mapped_heap = heap.Get();
        }
        return persistent_upload;
    }
    std::function<void(resource)> retain;

    static void check(HRESULT hr)
    {
        if (FAILED(hr)) throw std::runtime_error("D3D12 streaming heap HRESULT " + std::to_string(static_cast<unsigned long>(hr)));
    }
    resource create(size_t bytes)
    {
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = type;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = bytes; desc.Height = 1; desc.DepthOrArraySize = 1;
        desc.MipLevels = 1; desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        resource result;
        check(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &desc,
            state, nullptr, IID_PPV_ARGS(result.GetAddressOf())));
        return result;
    }
public:
    struct marker { uint64_t generation = 0; size_t position = 0; };
    void init(ID3D12Device* dev, size_t bytes, D3D12_HEAP_TYPE heap_type, D3D12_RESOURCE_STATES initial)
    {
        if (!dev || bytes < 2 || heap) throw std::invalid_argument("Invalid streaming heap initialization");
        device = dev; type = heap_type; state = initial;
        heap = create(bytes); capacity = bytes; get = bytes - 1; ++generation;
    }
    void set_retainer(std::function<void(resource)> callback) { retain = std::move(callback); }
    template<int Alignment> size_t alloc(size_t bytes)
    {
        static_assert(Alignment > 0 && (Alignment & (Alignment - 1)) == 0);
        constexpr size_t pad = Alignment - 1;
        const size_t limit = (std::numeric_limits<size_t>::max)();
        if (!heap || !bytes || bytes > limit - pad || put > limit - pad)
            throw std::invalid_argument("Invalid streaming allocation");
        const size_t size = (bytes + pad) & ~pad;
        size_t start = (put + pad) & ~pad;
        bool fits = false;
        if (start < capacity && size < capacity - start)
            fits = start > get || start + size < get;
        else if (put >= get && size < get) { start = 0; fits = true; }
        if (!fits)
        {
            if (!retain || size > limit - Alignment)
                throw std::length_error("Streaming heap capacity exhausted");
            const size_t required = size + Alignment;
            const size_t next_size = (std::max)(required, capacity <= limit / 2 ? capacity * 2 : limit);
            resource next = create(next_size);
            retain(heap); // If retention fails, leave the original allocation intact.
            heap = std::move(next); capacity = next_size; get = capacity - 1;
            put = start = 0; ++generation;
        }
        if (size > (std::numeric_limits<uint64_t>::max)() - allocated)
            throw std::overflow_error("Streaming allocation accounting overflow");
        put = start + size; allocated += size;
        return start;
    }
    marker get_current_put_pos_minus_one() const { return {generation, put ? put - 1 : capacity - 1}; }
    void set_get_pos(marker completed)
    {
        if (completed.generation == generation)
        {
            if (completed.position >= capacity) throw std::out_of_range("Invalid streaming completion marker");
            get = completed.position;
        }
    }
    // Requires retirement of ALL submissions using this heap on its queue.
    void reset_completed() { put = 0; get = capacity - 1; allocated = 0; ++generation; }
    uint64_t batch_bytes() const { return allocated; }
    void begin_batch() { allocated = 0; }
    ID3D12Resource* get_heap() const { return heap.Get(); }
    template<typename T> T* map(const D3D12_RANGE& range)
    {
        if (range.Begin > range.End || range.End > capacity) throw std::out_of_range("Invalid streaming map range");
        if (type == D3D12_HEAP_TYPE_UPLOAD)
            return reinterpret_cast<T*>(static_cast<char*>(upload_mapping()) + range.Begin);
        void* data = nullptr; const D3D12_RANGE no_read{0, 0};
        check(heap->Map(0, type == D3D12_HEAP_TYPE_UPLOAD ? &no_read : &range, &data));
        return reinterpret_cast<T*>(static_cast<char*>(data) + range.Begin);
    }
    template<typename T> T* map(size_t offset)
    {
        if (offset >= capacity) throw std::out_of_range("Invalid streaming map offset");
        if (type == D3D12_HEAP_TYPE_UPLOAD)
            return reinterpret_cast<T*>(static_cast<char*>(upload_mapping()) + offset);
        void* data = nullptr;
        const D3D12_RANGE read_range{0, 0};
        check(heap->Map(0, type == D3D12_HEAP_TYPE_UPLOAD ? &read_range : nullptr, &data));
        return reinterpret_cast<T*>(static_cast<char*>(data) + offset);
    }
    void unmap(const D3D12_RANGE& range) { if (type != D3D12_HEAP_TYPE_UPLOAD) heap->Unmap(0, &range); }
    void unmap() { if (type != D3D12_HEAP_TYPE_UPLOAD) heap->Unmap(0, nullptr); }
};
}
