#pragma once

#include <d3d12.h>
#include <wrl/client.h>
#include <mutex>
#include <cstdint>
#include <utility>
#include <stdexcept>
#include <atomic>
#include <memory>
#include "D3D12PostProcessSettings.h"

namespace d3d12
{
namespace ui {struct snapshot;}
// One embedding context per DLL. No HWND, CoreWindow or UI objects are retained
// here. The frontend owns presentation and the DIRECT queue; completed output
// textures are immutable snapshots and remain alive through host GPU use.
class presentation_context
{
    template<class T> using ptr = Microsoft::WRL::ComPtr<T>;
    std::mutex m_mutex;
    ptr<ID3D12Device> m_device;
    ptr<ID3D12CommandQueue> m_queue;
    ptr<ID3D12Resource> m_latest;
    std::uint64_t m_serial = 0;
    postprocess_settings m_postprocess;
    output_color_space m_color_space = output_color_space::srgb;
    float m_white_nits = 0.f;
    std::shared_ptr<ui::snapshot> m_overlay;
    std::atomic<bool> m_gpu_consumer{false};
public:
    bool gpu_consumer() const {return m_gpu_consumer.load(std::memory_order_acquire);}
    void set_gpu_consumer(bool value){m_gpu_consumer.store(value,std::memory_order_release);}
    void set_postprocess(postprocess_settings settings, bool preserve_independent = false)
    {
        settings.validate();std::lock_guard lock(m_mutex);
        if (preserve_independent)
        {
            settings.sharpening=m_postprocess.sharpening;settings.color_space=m_postprocess.color_space;
            settings.transfer=m_postprocess.transfer;settings.white_nits=m_postprocess.white_nits;
        }
        settings.validate();
        m_postprocess = settings;
    }
    void set_sharpening(float strength)
    {
        std::lock_guard lock(m_mutex);auto checked=m_postprocess;checked.sharpening=strength;checked.validate();m_postprocess=checked;
    }
    void set_hdr(output_color_space color,source_transfer transfer,float white)
    {
        std::lock_guard lock(m_mutex);auto checked=m_postprocess;
        checked.color_space=color;checked.transfer=transfer;checked.white_nits=white;checked.validate();m_postprocess=checked;
    }
    struct published_frame
    {
        ptr<ID3D12Resource> image;std::uint64_t serial;
        output_color_space color_space;float white_nits;
        ptr<ID3D12Device> device;ptr<ID3D12CommandQueue> queue;
        std::shared_ptr<ui::snapshot> overlay;
    };
    published_frame acquire_color_frame()
    {
        std::lock_guard lock(m_mutex);return {m_latest,m_serial,m_color_space,m_white_nits,m_device,m_queue,m_overlay};
    }
    postprocess_settings postprocess()
    {
        std::lock_guard lock(m_mutex);return m_postprocess;
    }
    void attach(ID3D12Device* device, ID3D12CommandQueue* queue)
    {
        if (!device || !queue || queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT)
            throw std::invalid_argument("D3D12 presentation requires a device and DIRECT queue");
        ptr<ID3D12Device> owner;
        if (FAILED(queue->GetDevice(IID_PPV_ARGS(owner.GetAddressOf()))))
            throw std::invalid_argument("Cannot query presentation queue device");
        ptr<IUnknown> first, second;
        device->QueryInterface(IID_PPV_ARGS(first.GetAddressOf()));
        owner->QueryInterface(IID_PPV_ARGS(second.GetAddressOf()));
        if (!first || first.Get() != second.Get())
            throw std::invalid_argument("Presentation device and queue do not match");
        std::lock_guard lock(m_mutex);
        if (m_device) throw std::logic_error("D3D12 presentation is already attached");
        m_device = device;
        m_queue = queue;
    }
    auto device_and_queue()
    {
        std::lock_guard lock(m_mutex);
        if (!m_device) throw std::logic_error("Host D3D12 presentation is not attached");
        return std::make_pair(m_device, m_queue);
    }
    // Called after ExecuteCommandLists on the SAME queue used by the frontend.
    // Queue ordering makes subsequent host sampling safe without CPU waiting.
    void publish(ID3D12Resource* immutable_output,output_color_space color=output_color_space::srgb,float white=0.f,std::shared_ptr<ui::snapshot> overlay={})
    {
        if(immutable_output)
        {
            const auto desc=immutable_output->GetDesc();
            const auto expected=color==output_color_space::srgb?DXGI_FORMAT_R8G8B8A8_UNORM:color==output_color_space::scrgb?DXGI_FORMAT_R16G16B16A16_FLOAT:DXGI_FORMAT_R10G10B10A2_UNORM;
            if((color!=output_color_space::srgb&&color!=output_color_space::scrgb&&color!=output_color_space::hdr10)||desc.Format!=expected||
                (color!=output_color_space::srgb&&(!std::isfinite(white)||white<=0||white>10000)))throw std::invalid_argument("Published frame color/format mismatch");
        }
        std::lock_guard lock(m_mutex);
        m_latest = immutable_output;m_color_space=color;m_white_nits=color==output_color_space::srgb?0.f:white;m_overlay=std::move(overlay);
        ++m_serial;
    }
    void refresh_overlay(std::shared_ptr<ui::snapshot> overlay)
    {
        std::lock_guard lock(m_mutex);m_overlay=std::move(overlay);if(m_latest)++m_serial;
    }
    ptr<ID3D12Resource> acquire(std::uint64_t& serial)
    {
        std::lock_guard lock(m_mutex);
        serial = m_serial;
        return m_latest;
    }
    void clear_frame()
    {
        std::lock_guard lock(m_mutex);
        m_latest.Reset();m_overlay.reset();m_color_space=output_color_space::srgb;m_white_nits=0;
    }
    void detach()
    {
        std::lock_guard lock(m_mutex);
        m_latest.Reset();m_overlay.reset();m_color_space=output_color_space::srgb;m_white_nits=0;m_gpu_consumer=false;
        m_queue.Reset();
        m_device.Reset();
    }
};
inline presentation_context& presentation()
{
    static presentation_context context;
    return context;
}
}
