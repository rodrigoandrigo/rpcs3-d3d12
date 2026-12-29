#ifdef _MSC_VER
#include "stdafx.h"
#include "D3D12CpuProfile.h"
#include "Utilities/RuntimeMenuProbe.h"
#include "../Overlays/overlay_debug_overlay.h"
#include "Input/pad_thread.h"
#include "D3D12VolumeAlias.h"
#include "D3D12SamplerBank.h"
#include "D3D12ResourceStates.h"
#include "stdafx_d3d12.h"
#include "D3D12DisplayTransfer.h"
#include "D3D12RuntimeStatus.h"
extern atomic_t<bool> g_user_asked_for_screenshot;
#include "D3D12Readback.h"
#include "D3D12SurfaceReadbackBatch.h"
#include "D3D12GSRender.h"
#include "D3D12GuestSurfaceGrid.h"
#include "D3D12TileTransfer.h"
#include "Emu/RSX/Core/RSXFrameProfile.h"
#include "Emu/RSX/Overlays/Shaders/shader_loading_dialog_native.h"
#include "D3D12MSAA.h"
#include "util/vm.hpp"
#include "Emu/Memory/vm_locking.h"
#include "../RSXOffload.h"
#include "../Host/MM.h"
#include "../RSXZCULL.h"
#include "Emu/System.h"
#include <wrl/client.h>
#include <dxgi1_4.h>
#include <d3d12sdklayers.h>
#include <thread>
#include <chrono>
#include <locale>
#include <codecvt>
#include <cmath>
#include <cstdlib>
#include "d3dx12.h"
#include <d3d11on12.h>
#include "D3D12Formats.h"
#include "D3D12CapabilityReport.h"
#include "D3D12Presentation.h"
#include "D3D12UwpPresentation.h"
#include "Emu/RSX/GSFrameBase.h"
#include "D3D12PipelineLibrary.h"
#include "D3D12ShaderCache.h"
#include "D3D12DRED.h"
#include "D3D12Failure.h"
#include "D3D12MotionShader.h"
#include "D3D12MotionPipeline.h"
#include "D3D12TemporalAA.h"
#include "D3D12TemporalJitter.h"

#include "../rsx_methods.h"
#include "../Core/RSXUwpOptions.h"

PFN_D3D12_CREATE_DEVICE wrapD3D12CreateDevice;
PFN_D3D12_GET_DEBUG_INTERFACE wrapD3D12GetDebugInterface;
PFN_D3D12_SERIALIZE_ROOT_SIGNATURE wrapD3D12SerializeRootSignature;
PFN_D3D11ON12_CREATE_DEVICE wrapD3D11On12CreateDevice;
pD3DCompile wrapD3DCompile;

ID3D12Device* g_d3d12_device = nullptr;


#define VERTEX_BUFFERS_SLOT 0
#define FRAGMENT_CONSTANT_BUFFERS_SLOT 1
#define VERTEX_CONSTANT_BUFFERS_SLOT 2
#define TEXTURES_SLOT 3
#define SAMPLERS_SLOT 4
#define VERTEX_TEXTURES_SLOT 6
#define VERTEX_SAMPLERS_SLOT 7
#define SCALE_OFFSET_SLOT 5

namespace
{

HMODULE D3D12Module;
HMODULE D3D11Module;
HMODULE D3DCompiler;

void loadD3D12FunctionPointers()
{
#ifdef RPCS3_UWP
	// UWP uses SDK imports; no unrestricted desktop LoadLibrary fallback.
	wrapD3D12CreateDevice = &D3D12CreateDevice;
	wrapD3D12GetDebugInterface = &D3D12GetDebugInterface;
	wrapD3D12SerializeRootSignature = &D3D12SerializeRootSignature;
	wrapD3D11On12CreateDevice = &D3D11On12CreateDevice;
	wrapD3DCompile = &D3DCompile;
#else
	D3D12Module = verify("d3d12.dll", LoadLibrary(L"d3d12.dll"));
	wrapD3D12CreateDevice = (PFN_D3D12_CREATE_DEVICE)GetProcAddress(D3D12Module, "D3D12CreateDevice");
	wrapD3D12GetDebugInterface = (PFN_D3D12_GET_DEBUG_INTERFACE)GetProcAddress(D3D12Module, "D3D12GetDebugInterface");
	wrapD3D12SerializeRootSignature = (PFN_D3D12_SERIALIZE_ROOT_SIGNATURE)GetProcAddress(D3D12Module, "D3D12SerializeRootSignature");
	D3D11Module = verify("d3d11.dll", LoadLibrary(L"d3d11.dll"));
	wrapD3D11On12CreateDevice = (PFN_D3D11ON12_CREATE_DEVICE)GetProcAddress(D3D11Module, "D3D11On12CreateDevice");
	D3DCompiler = verify("d3dcompiler_47.dll", LoadLibrary(L"d3dcompiler_47.dll"));
	wrapD3DCompile = (pD3DCompile)GetProcAddress(D3DCompiler, "D3DCompile");
#endif
}

void unloadD3D12FunctionPointers()
{
#ifndef RPCS3_UWP
	FreeLibrary(D3D12Module);
	FreeLibrary(D3D11Module);
	FreeLibrary(D3DCompiler);
#endif
}

/**
 * Wait until command queue has completed all task.
 */
void wait_for_command_queue(ID3D12Device *device, ID3D12CommandQueue *command_queue)
{
    d3d12::profile::scope profiling(d3d12::profile::queue_wait);
	ComPtr<ID3D12Fence> fence;
	CHECK_HRESULT(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())));
	struct event_owner
	{
		HANDLE handle = CreateEventExW(nullptr, nullptr, 0, EVENT_MODIFY_STATE | SYNCHRONIZE);
		~event_owner() { if (handle) CloseHandle(handle); }
	} event;
	if (!event.handle) CHECK_HRESULT(HRESULT_FROM_WIN32(GetLastError()));
	CHECK_HRESULT(fence->SetEventOnCompletion(1, event.handle));
	CHECK_HRESULT(command_queue->Signal(fence.Get(), 1));
	for (;;)
	{
		const auto completed = fence->GetCompletedValue();
		if (completed == UINT64_MAX)
		{
			CHECK_HRESULT(device->GetDeviceRemovedReason());
			CHECK_HRESULT(DXGI_ERROR_DEVICE_REMOVED);
		}
		if (completed >= 1)
			break;
		DWORD wait_result;
		{
			rsx::frame_profile::scope profile(rsx::frame_profile::metric::d3d12_queue_wait_event);
			wait_result = WaitForSingleObjectEx(event.handle, 1000, FALSE);
		}
		if (wait_result == WAIT_FAILED)
			CHECK_HRESULT(HRESULT_FROM_WIN32(GetLastError()));
		CHECK_HRESULT(device->GetDeviceRemovedReason());
	}
	CHECK_HRESULT(device->GetDeviceRemovedReason());
}
}

void D3D12GSRender::shader::release()
{
	pso->Release();
	root_signature->Release();
	vertex_buffer->Release();
	texture_descriptor_heap->Release();
	sampler_descriptor_heap->Release();
}

bool D3D12GSRender::invalidate_address(u32 addr)
{
	bool result = false;
	result |= invalidate_context_textures(addr, 1);
	return result;
}

D3D12DLLManagement::D3D12DLLManagement()
{
	loadD3D12FunctionPointers();
}

D3D12DLLManagement::~D3D12DLLManagement()
{
	unloadD3D12FunctionPointers();
}

namespace
{
	ComPtr<ID3DBlob> get_shared_root_signature_blob()
	{
		CD3DX12_ROOT_PARAMETER RP[8];

		// vertex buffer are bound each draw calls
		CD3DX12_DESCRIPTOR_RANGE vertex_buffer_descriptors(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0);
		RP[VERTEX_BUFFERS_SLOT].InitAsDescriptorTable(1, &vertex_buffer_descriptors, D3D12_SHADER_VISIBILITY_VERTEX);

		// fragment constants are bound each draw calls
		RP[FRAGMENT_CONSTANT_BUFFERS_SLOT].InitAsConstantBufferView(2, 0, D3D12_SHADER_VISIBILITY_PIXEL);

		// vertex constants are bound often
		CD3DX12_DESCRIPTOR_RANGE vertex_constant_buffer_descriptors(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 1);
		RP[VERTEX_CONSTANT_BUFFERS_SLOT].InitAsDescriptorTable(1, &vertex_constant_buffer_descriptors, D3D12_SHADER_VISIBILITY_VERTEX);

		// textures are bound often
		CD3DX12_DESCRIPTOR_RANGE texture_descriptors(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 16, 0);
		RP[TEXTURES_SLOT].InitAsDescriptorTable(1, &texture_descriptors, D3D12_SHADER_VISIBILITY_PIXEL);
		// samplers are bound often
		CD3DX12_DESCRIPTOR_RANGE sampler_descriptors(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 16, 0);
		RP[SAMPLERS_SLOT].InitAsDescriptorTable(1, &sampler_descriptors, D3D12_SHADER_VISIBILITY_PIXEL);
		CD3DX12_DESCRIPTOR_RANGE vertex_texture_descriptors(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 16);
		RP[VERTEX_TEXTURES_SLOT].InitAsDescriptorTable(1, &vertex_texture_descriptors, D3D12_SHADER_VISIBILITY_VERTEX);
		CD3DX12_DESCRIPTOR_RANGE vertex_sampler_descriptors(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 4, 0);
		RP[VERTEX_SAMPLERS_SLOT].InitAsDescriptorTable(1, &vertex_sampler_descriptors, D3D12_SHADER_VISIBILITY_VERTEX);

		// scale offset matrix are bound once in a while
		CD3DX12_DESCRIPTOR_RANGE scale_offset_descriptors(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 0);
		RP[SCALE_OFFSET_SLOT].InitAsDescriptorTable(1, &scale_offset_descriptors, D3D12_SHADER_VISIBILITY_ALL);

		Microsoft::WRL::ComPtr<ID3DBlob> root_signature_blob;
		Microsoft::WRL::ComPtr<ID3DBlob> error_blob;
		CHECK_HRESULT(wrapD3D12SerializeRootSignature(
			d3d12::address_of(CD3DX12_ROOT_SIGNATURE_DESC(8, RP, 0, 0)),
			D3D_ROOT_SIGNATURE_VERSION_1, root_signature_blob.GetAddressOf(), error_blob.GetAddressOf()));

		return root_signature_blob;
	}
}

D3D12GSRender::D3D12GSRender(rsx::context* ctx, rsx::display_output* display)
	: render_backend(ctx, display)
	, m_d3d12_lib()
	, m_guest_pages([](u32 page, u64 bytes, d3d12::guest_protection protection)
	{
        // Batch homogeneous committed guest ranges into a single OS protection
        // change. Mixed guest permissions retain the precise per-page fallback.
        const u8 required = protection == d3d12::guest_protection::writable ? vm::page_writable : vm::page_readable;
        if (bytes <= UINT32_MAX && vm::check_addr(page, required, static_cast<u32>(bytes)))
        {
            const auto mode = protection == d3d12::guest_protection::inaccessible ? utils::protection::no :
                protection == d3d12::guest_protection::readonly ? utils::protection::ro : utils::protection::rw;
            utils::memory_protect(vm::base(page), bytes, mode);
            return;
        }
        for (u64 offset = 0; offset < bytes; offset += 4096)
        {
            const u32 address = page + static_cast<u32>(offset);
            if (!vm::check_addr(address, vm::page_allocated)) continue;
            const auto mode = protection == d3d12::guest_protection::inaccessible || !vm::check_addr(address, vm::page_readable) ? utils::protection::no :
                protection == d3d12::guest_protection::readonly || !vm::check_addr(address, vm::page_writable) ? utils::protection::ro : utils::protection::rw;
            utils::memory_protect(vm::base(address), 4096, mode);
        }
	})
	, m_current_pso({})
{
	if (g_cfg.video.debug_output)
	{
		ComPtr<ID3D12Debug> debug;
		if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(debug.GetAddressOf())))) debug->EnableDebugLayer();
		else rsx_log.warning("D3D12 debug layer is unavailable");
	}
	d3d12::diagnostics::reset();
	d3d12::diagnostics::setup(nullptr); // DRED settings must precede device creation.
	std::tie(m_device, m_command_queue) = d3d12::create_uwp_device();
	d3d12::diagnostics::bind_device(m_device.Get());
	g_d3d12_device = m_device.Get();
    d3d12::runtime::begin_session();
    ComPtr<IDXGIFactory4> profile_factory;
    ComPtr<IDXGIAdapter1> profile_adapter;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(profile_factory.GetAddressOf()))) &&
        SUCCEEDED(profile_factory->EnumAdapterByLuid(m_device->GetAdapterLuid(), IID_PPV_ARGS(profile_adapter.GetAddressOf()))))
    {
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(profile_adapter->GetDesc1(&desc))) rsx_log.notice("D3D12 adapter: %s vendor=%x device=%x software=%u", std::wstring_convert<std::codecvt_utf8<wchar_t>>{}.to_bytes(desc.Description), desc.VendorId, desc.DeviceId, !!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE));
    }


	m_descriptor_stride_srv_cbv_uav = m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	m_descriptor_stride_dsv = m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
	m_descriptor_stride_rtv = m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	m_descriptor_stride_samplers = m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);

	// No renderer-owned swapchain: immutable offscreen frames go to the host.


	D3D12_DESCRIPTOR_HEAP_DESC current_texture_descriptors_desc = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 80 };
	CHECK_HRESULT(m_device->CreateDescriptorHeap(&current_texture_descriptors_desc, IID_PPV_ARGS(m_current_texture_descriptors.GetAddressOf())));
	D3D12_DESCRIPTOR_HEAP_DESC current_sampler_descriptors_desc = { D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 80 };
	CHECK_HRESULT(m_device->CreateDescriptorHeap(&current_sampler_descriptors_desc, IID_PPV_ARGS(m_current_sampler_descriptors.GetAddressOf())));
	m_cpu_descriptor_cache.init(m_current_texture_descriptors.Get(),m_current_sampler_descriptors.Get());
	current_texture_descriptors_desc.NumDescriptors = 4;
	current_sampler_descriptors_desc.NumDescriptors = 4;
	CHECK_HRESULT(m_device->CreateDescriptorHeap(&current_texture_descriptors_desc, IID_PPV_ARGS(m_current_vertex_texture_descriptors.GetAddressOf())));
	CHECK_HRESULT(m_device->CreateDescriptorHeap(&current_sampler_descriptors_desc, IID_PPV_ARGS(m_current_vertex_sampler_descriptors.GetAddressOf())));

	ComPtr<ID3DBlob> root_signature_blob = get_shared_root_signature_blob();

	CHECK_HRESULT(m_device->CreateRootSignature(0,
		root_signature_blob->GetBufferPointer(),
		root_signature_blob->GetBufferSize(),
		IID_PPV_ARGS(m_shared_root_signature.GetAddressOf())));

	// Transplanted ps3recomp subsystems, bound right after the root signature
	// they all key against (rsx_d3d12_backend's pso_lib_init takes the same
	// serialized root signature for the PSO key):
	//  - the PSO pipeline library + manifest + startup prebuild,
	//  - background read-ahead of the FXC disk cache written by compile_cached,
	//  - DRED auto-breadcrumb/page-fault diagnostics (gated by debug output).
	d3d12::pso::init(m_device.Get(), m_shared_root_signature.Get(),
		root_signature_blob->GetBufferPointer(), root_signature_blob->GetBufferSize(),
#ifdef RPCS3_UWP
        g_uwp_pso_library, g_uwp_single_pso_cache
#else
        true, false
#endif
    );
	d3d12::shader_cache::warm_readahead();


	m_per_frame_storage[0].init(m_device.Get());
    m_per_frame_storage[0].submission_epoch=&m_submission_epoch;
	m_per_frame_storage[0].reset();
	m_per_frame_storage[1].init(m_device.Get());
    m_per_frame_storage[1].submission_epoch=&m_submission_epoch;
	m_per_frame_storage[1].reset();
    m_query_pool.init(m_device.Get());
    if (g_cfg.video.debug_output)
        m_split_audit = std::make_unique<d3d12::barriers::queue_split_audit>(m_command_queue.Get());
    for (auto& storage : m_per_frame_storage)
    {
        storage.split_audit = m_split_audit.get();
        storage.on_submitted = [this](auto queue, auto lists, UINT count) { m_query_pool.submitted(queue, lists, count); };
    }

	m_output_scaling_pass.init(m_device.Get(), m_command_queue.Get());

	CHECK_HRESULT(
		m_device->CreateCommittedResource(
			d3d12::address_of(CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT)),
			D3D12_HEAP_FLAG_NONE,
			d3d12::address_of(CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R8G8B8A8_UNORM, 2, 2, 1, 1)),
			D3D12_RESOURCE_STATE_GENERIC_READ,
			nullptr,
			IID_PPV_ARGS(&m_dummy_texture))
			);

    D3D12_FEATURE_DATA_ARCHITECTURE architecture{};
    D3D12_FEATURE_DATA_D3D12_OPTIONS13 blend_options{};
    m_alpha_blend_factor_supported=SUCCEEDED(m_device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS13,&blend_options,sizeof(blend_options)))&&blend_options.AlphaBlendFactorSupported;
    rsx_log.notice("D3D12 constant-alpha blend factor support: %u",m_alpha_blend_factor_supported);
    // Dynamic streams are consumed once; reading the fenced upload arena
    // avoids COPY_DEST/read barriers serializing every draw on one scratch
    // buffer. Keep the scripted copy path as a differential reference.
    m_device->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE,&architecture,sizeof(architecture));
    m_direct_vertex_upload=true;
    if(const char* root=std::getenv("RPCS3_XBOX_TEST_ROOT"))
    {
        if(fs::is_file(std::string(root)+"/vertex-direct"))m_direct_vertex_upload=true;
        if(fs::is_file(std::string(root)+"/vertex-copy"))m_direct_vertex_upload=false;
    }
    rsx_log.notice("D3D12 dynamic vertex policy: direct=%u UMA=%u coherent=%u",m_direct_vertex_upload,architecture.UMA,architecture.CacheCoherentUMA);
	m_readback_resources.init(m_device.Get(), 1024 * 1024 * 128, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
	m_buffer_data.init(m_device.Get(), 1024 * 1024 * 16, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
	m_buffer_data.set_retainer([this](ComPtr<ID3D12Resource> old) {
		get_current_resource_storage().dirty_textures.push_back(std::move(old));
	});


	// The embedded frontend owns overlays. Do not initialize the retired D2D UI.
    d3d12::presentation().attach(m_device.Get(),m_command_queue.Get());
}

D3D12GSRender::~D3D12GSRender()
{
	if (!m_device)
		return;
	// Join/remove host workers even when their device has been lost.
	if (m_command_queue)
		try { d3d12::finish_uwp_frames(m_device.Get(), m_command_queue.Get()); } catch (...) {}
	HRESULT removed = m_device->GetDeviceRemovedReason();
	if (SUCCEEDED(removed) && m_command_queue)
	{
		try
		{
			wait_for_command_queue(m_device.Get(), m_command_queue.Get());
		}
		catch (...)
		{
			removed = m_device->GetDeviceRemovedReason();
			// On a healthy device a failed wait is not retirement proof.
			// Do not release storage whose GPU ownership is still unknown.
			if (SUCCEEDED(removed))
				std::terminate();
		}
	}
	if (FAILED(removed))
	{
		// Preserve the genuine removal reason, not a fence/close error.
		// A dead device cannot finish any remaining recorded work.
		try { d3d12::diagnostics::check_device(m_device.Get(), "renderer teardown"); } catch (...) {}
	}

	if(SUCCEEDED(removed))flush_deferred_blits();else m_deferred_blits.abandon();
	d3d12::pso::shutdown(SUCCEEDED(removed));
	d3d12::shader_cache::shutdown();
	d3d12::diagnostics::unbind_device(m_device.Get());
	d3d12::diagnostics::reset();

	m_guest_pages.clear();

	if (m_dummy_texture)
		m_dummy_texture->Release();
	m_per_frame_storage[0].release();
	m_per_frame_storage[1].release();
	m_output_scaling_pass.release();

	g_d3d12_device = nullptr;
	d3d12::presentation().detach();
}

rsx::device_status D3D12GSRender::check_device_status() const
{
	// The established DRED probe publishes the original removal status.
	// Reuse it rather than querying the driver on every FIFO tick.
	return d3d12::runtime::native_removed_reason.load() != 0
		? rsx::device_status::lost : rsx::device_status::ok;
}

void D3D12GSRender::on_init()
{
    if (m_ctx->rsxthr->overlay_manager())
    {
        auto [total,done]=d3d12::shader_cache::warm_progress();
        if (total)
        {
            rsx::shader_loading_dialog_native dialog(m_ctx->rsxthr);
            dialog.create(rsx::shader_loading_message,rsx::shader_loading_title);
            dialog.set_limit(0,total);dialog.set_limit(1,total);
            do
            {
                dialog.update_msg(0,rsx::shader_loading_progress(0,done,total));
                dialog.set_value(0,done);
                dialog.update_msg(1,rsx::shader_loading_progress(1,0,total));
                std::this_thread::sleep_for(std::chrono::milliseconds(16));
                std::tie(total,done)=d3d12::shader_cache::warm_progress();
            } while (done<total && !Emu.IsStopped());
            dialog.close();
        }
    }
    if (const char* test_root=std::getenv("RPCS3_XBOX_TEST_ROOT"); test_root && m_ctx->rsxthr->overlay_manager() && fs::is_file(std::string(test_root)+"/native-overlays"))
    {
        rsx::shader_loading_dialog_native dialog(m_ctx->rsxthr);
        dialog.create(rsx::shader_loading_message,rsx::shader_loading_title);
        dialog.set_limit(0,100);dialog.set_limit(1,100);
        for (u32 n : {0u,50u,100u})
        {
            dialog.update_msg(0,rsx::shader_loading_progress(0,100,100));dialog.set_value(0,100);
            dialog.update_msg(1,rsx::shader_loading_progress(1,n,100));dialog.set_value(1,n);
            d3d12::ui::checkpoint(*m_native_ui,*m_ctx->rsxthr,std::string(test_root)+fmt::format("/overlay-loading-%u.png",n));
        }
        dialog.close();
    }
    const bool qos = m_performance_policy.enable();
    rsx_log.notice("D3D12 process performance policy: high_qos=%u honor_timer_resolution=%u", qos, m_performance_policy.honors_timer_resolution());
    const char* capture = std::getenv("RPCS3_D3D12_SCENE_CAPTURE");
    const char* object_motion = std::getenv("RPCS3_D3D12_OBJECT_MOTION");
    const char* split_capture=std::getenv("RPCS3_D3D12_TAA_CAPTURE");
    const char* taa=std::getenv("RPCS3_D3D12_TAA");
    const char* fsr=std::getenv("RPCS3_D3D12_FSR");
    m_fsr_requested=fsr&&std::strcmp(fsr,"1")==0;
    const char* fsr_version=std::getenv("RPCS3_D3D12_FSR_VERSION");
    m_fsr_version=fsr_version&&*fsr_version?fsr_version:"3.1.";
    m_taa_enabled=m_fsr_requested||(taa&&std::strcmp(taa,"1")==0);
    m_temporal_split_capture=m_taa_enabled||(split_capture&&std::strcmp(split_capture,"1")==0);
    m_object_motion_enabled = m_temporal_split_capture || (object_motion && std::strcmp(object_motion,"1") == 0);
    m_scene_capture_enabled = m_object_motion_enabled || (capture && std::strcmp(capture,"1") == 0);
    m_scene_capture.enable(m_scene_capture_enabled);
    if (const char* lazy = std::getenv("RSX_D3D12_LAZY_CONTEXT_SURFACES"))
        m_lazy_context_surfaces = std::strcmp(lazy, "0") != 0;

	if (!m_device)
	{
		//Init must have failed
		fmt::throw_exception("No D3D12 device was created");
	}
	// Match the common renderer setting. The conservative host-label fallback
	// drains the GPU before the CPU write and must not be forced on every guest
	// semaphore when host labels are disabled (the default on GL and Vulkan).
	m_config.supports_host_gpu_labels = !!g_cfg.video.host_label_synchronization;
	m_config.supports_hw_a2c = true;
	m_config.supports_hw_msaa = true;
	if (const char* path = std::getenv("RSX_D3D12_CAPABILITIES_FILE"); path && *path)
	{
		if (!d3d12::format_contract::write_capability_report(m_device.Get(), path, m_config.supports_host_gpu_labels))
			rsx_log.warning("D3D12 capability report not written; use a new writable path.");
	}
}

bool D3D12GSRender::release_GCM_label(u32, u32, u32)
{
	if (!m_config.supports_host_gpu_labels)
		return false;
	// Complete GPU work before the common processor writes the guest label.
	copy_render_target_to_dma_location();
	auto& storage = get_current_resource_storage();
    const bool submitted=storage.pending_gpu_work||storage.segments.pending();
    if(submitted)
    {
        storage.close("guest_label");
        storage.execute(m_command_queue.Get());
    }
    if(m_label_completed_epoch!=m_submission_epoch)
    {
        wait_for_command_queue(m_device.Get(),m_command_queue.Get());
        m_label_completed_epoch=m_submission_epoch;
    }
    if(submitted)storage.set_new_command_list(true);
	return false;
}

void D3D12GSRender::on_semaphore_acquire_wait()
{
	process_surface_requests();
	auto& storage = get_current_resource_storage();
    // Polling a guest semaphore must not create empty GPU submissions.
    // Draws/clears mark the list, and execute/reset consume that mark.
    if (!storage.pending_gpu_work && !storage.segments.pending())
    {
        static u64 empty_waits = 0;
        if (++empty_waits % 4096 == 1) rsx_log.notice("D3D12 avoided empty semaphore submissions: %llu", empty_waits);
        return;
    }
	storage.close("semaphore_wait");
	storage.execute(m_command_queue.Get());
	storage.set_new_command_list();
}

void D3D12GSRender::on_shutdown()
{
    if(m_device&&SUCCEEDED(m_device->GetDeviceRemovedReason()))flush_deferred_blits();
    else m_deferred_blits.abandon();
    if (m_device && m_command_queue)
    {
        try
        {
            d3d12::finish_uwp_frames(m_device.Get(), m_command_queue.Get());
        }
        catch (...)
        {
            if (SUCCEEDED(m_device->GetDeviceRemovedReason()))
                throw;
            d3d12::diagnostics::check_device(m_device.Get(), "host frame shutdown");
        }
    }
    if (m_device && SUCCEEDED(m_device->GetDeviceRemovedReason()))
    {
        if (auto frame = d3d12::drain_uwp_frames(); frame && m_frame && m_frame->can_consume_frame())
            m_frame->present_frame(std::move(frame->pixels), frame->width * 4, frame->width, frame->height, true);
    }
    else
    {
        // Do not replay a frame owned by a different renderer generation.
        (void)d3d12::drain_uwp_frames();
    }
	m_cpu_access_queue.close();
	m_guest_pages.clear();
	d3d12::presentation().clear_frame();
    m_performance_policy.reset();
}

bool D3D12GSRender::on_local_task(rsx::FIFO::state state)
{
	struct scoped_flush_inhibit
	{
		bool& value;
		bool previous;
		~scoped_flush_inhibit() { value = previous; }
	} scope{m_tiled_flush_inhibited, m_tiled_flush_inhibited};
	m_tiled_flush_inhibited |= state == rsx::FIFO::state::lock_wait;
	process_surface_requests();
	if (has_pending_tiled_vm_unmap() &&
		(state == rsx::FIFO::state::lock_wait || !flush_and_retire_tiled_attachment()))
		return false;
	apply_surface_invalidations();
	return true;
}

// clear_surface is now dispatched through the current RSX virtual hook.
// Semaphore/writeback integration must use the current framebuffer barriers;
// the removed do_method hook was never invoked by this version of RSX.

bool D3D12GSRender::end_draw()
{
    // Legacy CPU-side vertex/texture/attachment preparation can use sudo VM aliases.
    // Materialize before those consumers; pure blit chains retain GPU ownership.
    flush_deferred_blits();
	auto& clause = m_ctx->register_state->current_draw_clause;
	if (!clause.empty())
	{
		clause.begin();
		bool first = true;
		do
		{
			if (!first) clause.execute_pipeline_dependencies(m_ctx);
			first = false;
			emit_draw();
			// A normal early return from emit_draw may leave a clean
			// owner. Retire it too; never hide failed dirty publication.
			if (has_tiled_attachment() && !flush_and_retire_tiled_attachment())
				fmt::throw_exception("D3D12 tiled color draw writeback could not be completed");
		} while (clause.next());
		// next() restores the range cursor to zero after the final subdraw.
		// end() selects the last range instead and breaks RSX's cleanup contract
		// (including an underflow for inline draws with no range entries).
	}
	return true;
}

// Capacity submissions are independent of guest flips: no Present, publication,
// implicit clear or guest semaphore write. Queue completion gates every reuse.
void D3D12GSRender::reclaim_batch_capacity()
{
	auto& storage = get_current_resource_storage();
	if (m_buffer_data.batch_bytes() < 64ull * 1024 * 1024 &&
		storage.retired_descriptor_heaps.size() < 4 &&
		storage.recorded_objects.bytes() < 512ull * 1024 * 1024 &&
        storage.retired_command_lists.size() < 64 &&
		storage.render_targets_descriptors_heap_index + 8 <= 10000 &&
		storage.depth_stencil_descriptor_heap_index + 2 <= 10000)
		return;
	collect_retired_surfaces(storage);
	storage.close("capacity_reclaim");
	storage.execute(m_command_queue.Get());
	wait_for_command_queue(m_device.Get(), m_command_queue.Get());
	storage.confirm_queue_completion();
	storage.reset();
	storage.dirty_textures.clear();
	storage.retired_surfaces.clear();
	storage.temporary_passes.clear();
	storage.retired_descriptor_heaps.clear();
	storage.recorded_objects.clear_completed();
	storage.ram_framebuffer.Reset();
	m_buffer_data.reset_completed();
	m_readback_resources.reset_completed();
	m_ctx->graphics_state |= rsx::pipeline_state::rtt_config_dirty;
	d3d12::set_sample_positions(m_device.Get(), storage.command_list.Get(), m_active_sample_pattern);
}

namespace
{
	bool native_stencil_blocks_color(const D3D12_DEPTH_STENCIL_DESC& ds)
	{
		return ds.StencilEnable && ds.FrontFace.StencilFunc == D3D12_COMPARISON_FUNC_NEVER &&
			ds.BackFace.StencilFunc == D3D12_COMPARISON_FUNC_NEVER;
	}

	d3d12::guest_z24s8_writes native_guest_zeta_writes(const D3D12_DEPTH_STENCIL_DESC& ds, bool shared_proof = false)
	{
		// Only the shared path excludes depth-bounds and revalidates both
		// compare functions. Ordinary watches keep the original fallback.
		const bool depth_never = shared_proof && ds.DepthEnable && ds.DepthFunc == D3D12_COMPARISON_FUNC_NEVER;
		const bool depth_always = !ds.DepthEnable || ds.DepthFunc == D3D12_COMPARISON_FUNC_ALWAYS;
		const auto face_bits = [&](const D3D12_DEPTH_STENCILOP_DESC& face) -> u8
		{
			const auto bits = [&](D3D12_STENCIL_OP op) -> u8 { return op == D3D12_STENCIL_OP_KEEP ? 0 : ds.StencilWriteMask; };
			const u8 fail = bits(face.StencilFailOp), pass = bits(face.StencilPassOp), zfail = bits(face.StencilDepthFailOp);
			return shared_proof
				? d3d12::reachable_stencil_op_bits(fail, pass, zfail, face.StencilFunc == D3D12_COMPARISON_FUNC_ALWAYS,
					face.StencilFunc == D3D12_COMPARISON_FUNC_NEVER, depth_always, depth_never)
				: static_cast<u8>(fail | pass | zfail);
		};
		const bool z = ds.DepthEnable && !depth_never && (!shared_proof || !native_stencil_blocks_color(ds)) &&
			ds.DepthWriteMask == D3D12_DEPTH_WRITE_MASK_ALL;
		return {z, static_cast<u8>(ds.StencilEnable ? face_bits(ds.FrontFace) | face_bits(ds.BackFace) : 0)};
	}
}

// Share the staging layout proof across stale exact-base and interior
// aliases. Size and row alignment are derived from the RSX format,
// never inferred from the host attachment that owns the bytes.
template <typename Texture>
u32 D3D12GSRender::linear_2d_guest_span(const Texture& texture, u32 address, bool allow_depth_words,
	bool allow_main_cross_page)
{
	const auto location = texture.location();
	const auto pitch = texture.pitch();
	const auto format = texture.format() & ~(CELL_GCM_TEXTURE_LN | CELL_GCM_TEXTURE_UN);
	switch (format)
	{
	case CELL_GCM_TEXTURE_B8:
	case CELL_GCM_TEXTURE_R5G6B5:
	case CELL_GCM_TEXTURE_A8R8G8B8:
	case CELL_GCM_TEXTURE_D8R8G8B8:
	case CELL_GCM_TEXTURE_G8B8:
	case CELL_GCM_TEXTURE_X16:
	case CELL_GCM_TEXTURE_Y16_X16:
	case CELL_GCM_TEXTURE_X32_FLOAT:
	case CELL_GCM_TEXTURE_W16_Z16_Y16_X16_FLOAT:
	case CELL_GCM_TEXTURE_W32_Z32_Y32_X32_FLOAT:
		break;
	case CELL_GCM_TEXTURE_DEPTH16:
	case CELL_GCM_TEXTURE_DEPTH16_FLOAT:
	case CELL_GCM_TEXTURE_DEPTH24_D8:
	case CELL_GCM_TEXTURE_DEPTH24_D8_FLOAT:
		if (!allow_depth_words)
			return 0;
		break;
	default:
		return 0;
	}
	const u32 unit = rsx::get_format_block_size_in_bytes(format);
	const u64 bytes = u64(pitch) * texture.height();
	if (!unit || (address % unit) ||
		texture.get_extended_texture_dimension() != rsx::texture_dimension_extended::texture_dimension_2d ||
		(location != CELL_GCM_LOCATION_LOCAL && location != CELL_GCM_LOCATION_MAIN) ||
		texture.cubemap() || !texture.border_type() || texture.get_exact_mipmap_count() != 1 ||
		texture.depth() != 1 || !(texture.format() & CELL_GCM_TEXTURE_LN) ||
		!texture.width() || texture.width() > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
		texture.height() > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
		pitch < u32(texture.width()) * unit || pitch % unit ||
		!bytes || bytes > UINT32_MAX || bytes > (1ull << 32) - address ||
		(location == CELL_GCM_LOCATION_MAIN &&
			(bytes > (1ull << 32) - texture.offset() ||
			 (!allow_main_cross_page && bytes > 0x100000ull - (texture.offset() & 0xfffff)))) ||
		get_texture_size(texture) != bytes)
		return 0;
	return static_cast<u32>(bytes);
}
template <typename Texture>
bool D3D12GSRender::verify_linear_2d_guest_layout(const Texture& texture, u32 address, u32 bytes, bool defer_local_tile_check)
{
	if (!bytes)
		return false;
	const auto location = texture.location();
	const auto offset = texture.offset();
	if (location != CELL_GCM_LOCATION_LOCAL || !defer_local_tile_check)
	{
		static const bool exact_mapping = []
		{
			const auto* value = std::getenv("RSX_D3D12_EXACT_LINEAR_TEXTURE_MAPPING");
			return value && value[0] == '1' && !value[1];
		}();
		const auto& fw = *m_ctx->rsxthr;
		if (exact_mapping)
		{
			if (u64(address) + bytes > (1ull << 32))
				return false;
			const auto range = utils::address_range32::start_length(address, bytes);
			const auto mapping = fw.read_tile_mapping();
			// A MAIN tile elsewhere no longer rules out a linear
			// snapshot. Check both original IO and physical bytes.
			if (location == CELL_GCM_LOCATION_MAIN)
			{
				if (!mapping.matches_linear_main_range(offset, range))
					return false;
			}
			else if (location != CELL_GCM_LOCATION_LOCAL ||
				!mapping.matches_linear_local_range(offset, range))
				return false;
		}
		else
		{
			for (const auto& tile : fw.snapshot_tiles())
				if (tile.bound && tile.location == location && (location == CELL_GCM_LOCATION_MAIN ||
					(u64(tile.offset) < u64(offset) + bytes && u64(offset) < u64(tile.offset) + tile.size)))
					return false;
		}
	}
	if (!vm::check_addr(address, vm::page_readable, bytes) ||
		rsx::get_address(m_ctx, offset, location, bytes) != address)
		return false;
	const auto layout = rsx::get_subresources_layout(m_ctx, texture);
	if (layout.size() != 1)
		return false;
	const auto& sub = layout.front();
	const auto unit = rsx::get_format_block_size_in_bytes(texture.format() & ~(CELL_GCM_TEXTURE_LN | CELL_GCM_TEXTURE_UN));
	// The admitted linear formats are uncompressed, single-texel
	// words. Match the uploader's actual rows as well as its address.
	return !sub.layer && !sub.level && !sub.border && sub.depth == 1 &&
		sub.width_in_texel == texture.width() && sub.height_in_texel == texture.height() &&
		sub.width_in_block == sub.width_in_texel && sub.height_in_block == sub.height_in_texel &&
		u64(sub.pitch_in_block) * unit == texture.pitch() && sub.data.size() == bytes &&
		sub.data.data() == vm::_ptr<const u8>(address);
}


u32 D3D12GSRender::tiled_draw_texture_word(u8 raw_format, bool vertex)
{
	const u8 format = raw_format & ~(CELL_GCM_TEXTURE_LN | CELL_GCM_TEXTURE_UN);
	if (vertex)
	{
		if (format == CELL_GCM_TEXTURE_X32_FLOAT || format == CELL_GCM_TEXTURE_W32_Z32_Y32_X32_FLOAT)
			return rsx::get_format_block_size_in_bytes(format);
		return 0;
	}
	switch (format)
	{
	case CELL_GCM_TEXTURE_R5G6B5:
	case CELL_GCM_TEXTURE_G8B8:
	case CELL_GCM_TEXTURE_A8R8G8B8:
		return rsx::get_format_block_size_in_bytes(format);
	default:
		return 0;
	}
}

bool D3D12GSRender::tiled_draw_texture_gate(bool metadata_ready, bool mixed_local_depth) const
{
	static const bool enabled = []
	{
		const auto* value = std::getenv("RSX_D3D12_TILED_LOCAL_TEXTURE");
		return value && value[0] == '1' && !value[1];
	}();
	static const bool mixed_sources = []
	{
		const auto* value = std::getenv("RSX_D3D12_TILED_COLOR_LOCAL_DEPTH_TEXTURES");
		return value && value[0] == '1' && !value[1];
	}();
	const bool local_only = mixed_local_depth && !mixed_sources;
	const auto& regs = *m_ctx->register_state;
	static const bool vertex_enabled = []
	{
		const auto* value = std::getenv("RSX_D3D12_TILED_VERTEX_LOCAL_TEXTURE");
		return value && value[0] == '1' && !value[1];
	}();
	static const bool vertex_main_enabled = []
	{
		const auto* value = std::getenv("RSX_D3D12_TILED_VERTEX_MAIN_TEXTURE");
		return value && value[0] == '1' && !value[1];
	}();
	static const bool vertex_batch = []
	{
		const auto* value = std::getenv("RSX_D3D12_TILED_VERTEX_TEXTURE_BATCH");
		return value && value[0] == '1' && !value[1];
	}();
	static const bool mixed_local_vertex = []
	{
		const auto* value = std::getenv("RSX_D3D12_TILED_COLOR_LOCAL_DEPTH_VERTEX_TEXTURE");
		return value && value[0] == '1' && !value[1];
	}();
	u32 admitted_vertex = 0;
	u32 count = 0;
	const u32 limit = local_only ? 1u : 4u;
	for (u32 i = 0; i < regs.vertex_textures.size(); ++i)
	{
		const auto& texture = regs.vertex_textures[i];
		if (!texture.enabled())
			continue;
		const bool location_supported = (texture.location() == CELL_GCM_LOCATION_LOCAL && vertex_enabled) ||
			(texture.location() == CELL_GCM_LOCATION_MAIN && vertex_main_enabled && tiled_texture_snapshots_enabled());
		const bool unsupported_mixed_vertex = mixed_local_depth &&
			(!mixed_local_vertex || texture.location() != CELL_GCM_LOCATION_LOCAL ||
			 tiled_draw_texture_word(texture.format(), true) != 4 || admitted_vertex);
		if (!location_supported || unsupported_mixed_vertex || (!vertex_batch && admitted_vertex) || ++count > limit ||
			texture.get_extended_texture_dimension() != rsx::texture_dimension_extended::texture_dimension_2d ||
			texture.cubemap() || !texture.border_type() || texture.depth() != 1 ||
			texture.get_exact_mipmap_count() != 1 || !(texture.format() & CELL_GCM_TEXTURE_LN) ||
			!tiled_draw_texture_word(texture.format(), true) ||
			!texture.width() || !texture.height() || texture.width() > 2048 || texture.height() > 2048)
			return false;
		admitted_vertex |= 1u << i;
	}

	u32 admitted = 0;
	for (u32 i = 0; i < regs.fragment_textures.size(); ++i)
	{
		const auto& texture = regs.fragment_textures[i];
		if (!texture.enabled())
			continue;
		const bool location_supported =
			(texture.location() == CELL_GCM_LOCATION_LOCAL && enabled) ||
			(!local_only && texture.location() == CELL_GCM_LOCATION_MAIN && tiled_texture_snapshots_enabled());
		if ((admitted_vertex && (!vertex_batch || mixed_local_depth)) || !location_supported || ++count > limit ||
			texture.get_extended_texture_dimension() != rsx::texture_dimension_extended::texture_dimension_2d ||
			texture.cubemap() || !texture.border_type() || texture.depth() != 1 ||
			texture.get_exact_mipmap_count() != 1 || !(texture.format() & CELL_GCM_TEXTURE_LN) ||
			!tiled_draw_texture_word(texture.format()) ||
			!texture.width() || !texture.height() || texture.width() > 2048 || texture.height() > 2048)
			return false;
		admitted |= 1u << i;
	}
	return !metadata_ready || (!(m_ctx->program.vp_metadata.referenced_textures_mask & ~admitted_vertex) &&
		!(m_ctx->program.fp_metadata.referenced_textures_mask & ~admitted));
}

template <typename Texture>
std::vector<std::byte> D3D12GSRender::snapshot_tiled_draw_local_texture(const Texture& texture, u32 address, bool mixed_local_depth)
{
	static const bool transparent_tile = []
	{
		const auto* value = std::getenv("RSX_D3D12_TILED_LOCAL_TRANSPARENT_TEXTURE");
		return value && value[0] == '1' && !value[1];
	}();
	static const bool adjacent_tiles = []
	{
		const auto* value = std::getenv("RSX_D3D12_TILED_LOCAL_TRANSPARENT_TEXTURE_ADJACENT");
		return value && value[0] == '1' && !value[1];
	}();
	constexpr bool vertex = std::is_same_v<Texture, rsx::vertex_texture>;
	static const bool vertex_transparent_tile = []
	{
		const auto* value = std::getenv("RSX_D3D12_TILED_VERTEX_LOCAL_TRANSPARENT_TEXTURE");
		return value && value[0] == '1' && !value[1];
	}();
	static const bool vertex_float4_local_tile = []
	{
		const auto* value = std::getenv("RSX_D3D12_TILED_VERTEX_LOCAL_FLOAT4_TEXTURE");
		return value && value[0] == '1' && !value[1];
	}();
	const u32 word = tiled_draw_texture_word(texture.format(), vertex);
	// Proven transparent LOCAL rows are copied as bytes. No MAIN
	// permutation or conversion occurs while taking this snapshot.
	const bool allow_local_tiles = transparent_tile && (!vertex || (vertex_transparent_tile && !mixed_local_depth)) &&
		(word == 2 || word == 4 || (vertex && word == 16 && vertex_float4_local_tile));
	const u32 bytes = linear_2d_guest_span(texture, address);
	const u64 local_begin = rsx::constants::local_mem_base;
	const u64 end = u64(address) + bytes;
	if (!tiled_draw_texture_gate(true, mixed_local_depth) || texture.location() != CELL_GCM_LOCATION_LOCAL ||
		!word || !bytes || bytes > 32u * 1024 * 1024 || address < local_begin ||
		end > local_begin + m_ctx->rsxthr->local_mem_size ||
		!m_guest_pages.surface_hits(address, bytes).empty() ||
		!m_cpu_access_queue.can_read_protected_guest_baseline() ||
		!verify_linear_2d_guest_layout(texture, address, bytes, allow_local_tiles))
		fmt::throw_exception("D3D12 tiled draw requires an exact unowned LOCAL texture");

	const rsx::surface_row_span rows{texture.pitch(), u32(texture.width()) * word, texture.height()};
	std::vector<std::byte> dense(rows.packed_bytes());
	if (!d3d12::snapshot_unowned_local_rows(*m_ctx->rsxthr, texture.offset(), address, rows,
		d3d12::local_snapshot_extent::full_pitch, allow_local_tiles, adjacent_tiles, dense))
		fmt::throw_exception("D3D12 tiled draw could not capture the private LOCAL texture mapping");
	return dense;
}

rsx::surface_row_span D3D12GSRender::watched_grid(const watched_surface& surface)
{
	auto* image = surface.resource.Get();
	const auto extent = d3d12::guest_size(image);
	return d3d12::guest_surface_rows(extent.width, extent.height, image->GetDesc().SampleDesc.Count,
		surface.pitch, surface.color, surface.depth, surface.is_depth);
}
bool D3D12GSRender::native_texture_read_conflicts(u64 source_key, u32 address, rsx::surface_row_span rows)
{
	const auto& source = m_watched_surfaces.at(source_key);
	if (source.blit_view_stale || source.shared_writeback_pending || !rows.valid() ||
		rows.occupied_bytes() > UINT32_MAX || rows.occupied_bytes() > (1ull << 32) - address)
		return true;
	if (m_watched_surfaces.size() == 1)
		return false;

	const auto all_bits = d3d12::guest_lane_authority(1, 1);
	for (const auto key : m_guest_pages.surface_hits(address, static_cast<u32>(rows.occupied_bytes())))
	{
		if (key == source_key)
			continue;
		const auto& owner = m_watched_surfaces.at(key);
		if (owner.shared_writeback_pending)
		{
			// An older clipped plan cannot bound an unresolved draw.
			const auto full = watched_grid(owner);
			if (!full.valid() || full.occupied_bytes() > (1ull << 32) - owner.address ||
				rows.intersects(address, full, owner.address))
				return true;
		}
		else if (owner.needs_writeback())
		{
			const auto plan = describe_surface_writeback(owner);
			if (!plan.range.rows.valid() || plan.conflicts({rows, address, 0}, all_bits))
				return true;
		}
	}
	return false;
}

bool D3D12GSRender::matching_linear_texture_format(const watched_surface& surface, u32 texture_format)
{
	if (surface.is_depth)
		return false;
	const auto native = surface.resource->GetDesc().Format;
	// Match guest storage as well as the native format. In particular,
	// D8 is not A8 despite the shared DXGI format: alpha is implicit.
	switch (texture_format & ~(CELL_GCM_TEXTURE_LN | CELL_GCM_TEXTURE_UN))
	{
	case CELL_GCM_TEXTURE_A8R8G8B8:
		return surface.color == rsx::surface_color_format::a8r8g8b8 && native == DXGI_FORMAT_B8G8R8A8_UNORM;
	case CELL_GCM_TEXTURE_B8:
		return surface.color == rsx::surface_color_format::b8 && native == DXGI_FORMAT_R8_UNORM;
	case CELL_GCM_TEXTURE_R5G6B5:
		return surface.color == rsx::surface_color_format::r5g6b5 && native == DXGI_FORMAT_B5G6R5_UNORM;
	case CELL_GCM_TEXTURE_G8B8:
		// Both the native R8G8 view and memory upload use the portable mapping.
		return surface.color == rsx::surface_color_format::g8b8 && native == DXGI_FORMAT_R8G8_UNORM;
	case CELL_GCM_TEXTURE_X32_FLOAT:
		// One endian-swapped guest float feeds all four shader channels.
		return surface.color == rsx::surface_color_format::x32 && native == DXGI_FORMAT_R32_FLOAT;
	case CELL_GCM_TEXTURE_W16_Z16_Y16_X16_FLOAT:
		// Both paths preserve RGBA order and swap bytes per scalar.
		return surface.color == rsx::surface_color_format::w16z16y16x16 && native == DXGI_FORMAT_R16G16B16A16_FLOAT;
	case CELL_GCM_TEXTURE_W32_Z32_Y32_X32_FLOAT:
		return surface.color == rsx::surface_color_format::w32z32y32x32 && native == DXGI_FORMAT_R32G32B32A32_FLOAT;
	default:
		return false;
	}
}

std::vector<u64> D3D12GSRender::sampled_2d_reconciliation_candidates()
{
	std::vector<u64> candidates;
	if (m_watched_surfaces.size() < 2)
		return candidates;
	const auto consider = [&](const auto& textures, u32 referenced, u32 count)
	{
		for (u32 slot = 0; slot < count; ++slot)
		{
			const auto& texture = textures[slot];
			if (!(referenced & (1u << slot)) || !texture.enabled() ||
				texture.get_extended_texture_dimension() != rsx::texture_dimension_extended::texture_dimension_2d)
				continue;
			const auto address = rsx::get_address(m_ctx, texture.offset(), texture.location());
			auto& cache = surface_cache();
			auto* color = cache.get_texture_from_render_target_if_applicable(address);
			auto* depth = cache.get_texture_from_depth_stencil_if_applicable(address);
			if ((!color && !depth) || (color && depth))
				continue; // A second native alias must not replace the selected source.
			auto* image = color ? color : depth;
			const bool bound_here = depth
				? (cache.m_bound_depth_stencil.first == address && cache.m_bound_depth_stencil.second == image)
				: std::any_of(cache.m_bound_render_targets.begin(), cache.m_bound_render_targets.end(),
					[image](const auto& entry) { return entry.second == image; });
			if (depth && !bound_here)
				continue; // A depth source must keep its native sampling identity.
			const auto key = (1ull << 63) | reinterpret_cast<u64>(image);
			const auto found = m_watched_surfaces.find(key);
			if (found == m_watched_surfaces.end() || found->second.owner != m_ctx ||
				found->second.address != address || found->second.is_depth != (depth != nullptr) ||
				found->second.pitch != texture.pitch() ||
				found->second.shared_writeback_pending ||
				std::find(candidates.begin(), candidates.end(), key) != candidates.end())
				continue;
			const auto& record = found->second;
			const auto desc = image->GetDesc();
			if (depth)
			{
				const auto format = texture.format() & ~(CELL_GCM_TEXTURE_LN | CELL_GCM_TEXTURE_UN);
				const bool d16 = format == CELL_GCM_TEXTURE_DEPTH16 &&
					record.depth == rsx::surface_depth_format2::z16_uint && desc.Format == DXGI_FORMAT_R16_TYPELESS;
				const bool d24 = format == CELL_GCM_TEXTURE_DEPTH24_D8 &&
					record.depth == rsx::surface_depth_format2::z24s8_uint && desc.Format == DXGI_FORMAT_R24G8_TYPELESS;
				const bool d24f = format == CELL_GCM_TEXTURE_DEPTH24_D8_FLOAT &&
					record.depth == rsx::surface_depth_format2::z24s8_float && desc.Format == DXGI_FORMAT_R32G8X24_TYPELESS;
				if (!d16 && !d24 && !d24f)
					continue;
			}
			else if (!matching_linear_texture_format(record, texture.format()))
				continue;
			if (bound_here && ((!depth && !d3d12::bit_exact_color_restore_word(desc.Format)) ||
				record.blit_view_stale || !record.common ||
				cache.is_transient_color_view(image) || cache.m_shared_draw_color_count))
				continue;
			const auto extent = d3d12::guest_size(image);
			if (desc.SampleDesc.Count != 1 || desc.Width != extent.width || desc.Height != extent.height ||
				extent.width != texture.width() || extent.height != texture.height())
				continue;
			const auto span = linear_2d_guest_span(texture, address, depth != nullptr);
			if (span && native_texture_read_conflicts(key, address, watched_grid(record)) &&
				verify_linear_2d_guest_layout(texture, address, span))
				candidates.push_back(key);
		}
	};
	consider(m_ctx->register_state->fragment_textures, m_ctx->program.fp_metadata.referenced_textures_mask, 16);
	consider(m_ctx->register_state->vertex_textures, m_ctx->program.vp_metadata.referenced_textures_mask, 4);
	return candidates;
}

void D3D12GSRender::emit_draw()
{
    d3d12::profile::scope profiling(d3d12::profile::draw);
    d3d12::runtime::operation drawing(d3d12::runtime::stage::draw);
    // Device health is checked at recording/submission boundaries, not per draw.
    d3d12::runtime::last_operation="prepare_render_targets";
	// Recorded objects own pending GPU uses independently of cache membership.
	{
		d3d12::profile::scope maintenance(d3d12::profile::draw_maintenance);
		trim_context_textures(false);
		reclaim_batch_capacity();
	}
    get_current_resource_storage().pending_gpu_work = true;
	std::chrono::time_point<steady_clock> start_duration = steady_clock::now();
	const bool refresh_programs = [&] {
		d3d12::profile::scope targets(d3d12::profile::draw_targets);
		return prepare_render_targets(get_current_resource_storage().command_list.Get(), true, rsx::context_draw);
	}();
	m_timers.prepare_rtt_duration += std::chrono::duration_cast<std::chrono::microseconds>(steady_clock::now() - start_duration).count();
	if (!m_ctx->graphics_state.test(rsx::pipeline_state::rtt_config_valid)) return;

	// Target preparation can retire a stale native image after the core's
	// first sampler pass. Resolve from the final cache before selecting the
	// shader and its texture coordinates, including for later subdraws.
	if (refresh_programs)
		m_ctx->core.resolve_draw_programs_after_rebind();
	const u64 depth_key = m_tiled_attachment_keys[1];
	const auto* linear_depth = depth_key ? m_watched_surfaces.at(depth_key).tiled->local_seed() : nullptr;
	const bool mixed_local = linear_depth && !linear_depth->is_main();
	if (has_tiled_attachment() && !tiled_draw_texture_gate(true, mixed_local))
	{
		if (!flush_and_retire_tiled_attachment())
			fmt::throw_exception("D3D12 could not release the unused tiled attachment");
		fmt::throw_exception("D3D12 tiled draw has unsupported texture references");
	}

    d3d12::runtime::last_operation="load_program";
	std::chrono::time_point<steady_clock> program_load_start = steady_clock::now();
	{ d3d12::profile::scope programs(d3d12::profile::draw_programs); load_program(); }
	std::chrono::time_point<steady_clock> program_load_end = steady_clock::now();
	m_timers.program_load_duration += std::chrono::duration_cast<std::chrono::microseconds>(program_load_end - program_load_start).count();

	if (!m_ctx->program.fragment_program.valid)
	{
		return;
	}
    prepare_motion_shader(m_current_vertex_shader,true);
    prepare_motion_shader(m_current_fragment_shader,false);

	std::optional<d3d12::profile::scope> preflight_profiling{std::in_place, d3d12::profile::draw_preflight};
	// Tiled draws never enter ordinary texture alias/writeback planning.
	// Stage every referenced source before filling any texture
	// descriptor or recording its upload. A later failed source cannot
	// leave a partly assembled texture set for this tiled draw.
	u32 fragment_guest_snapshots = has_tiled_attachment() ? m_ctx->program.fp_metadata.referenced_textures_mask : 0;
	u32 vertex_guest_snapshots = has_tiled_attachment() ? m_ctx->program.vp_metadata.referenced_textures_mask : 0;
	std::array<std::vector<std::byte>, 16> tiled_draw_snapshots;
	std::array<std::vector<std::byte>, 4> tiled_draw_vertex_snapshots;
	if (fragment_guest_snapshots || vertex_guest_snapshots)
	{
		try
		{
			const auto& fw = *m_ctx->rsxthr;
			const auto mapping_stamp = [&]
			{
				const auto guard = fw.read_tile_mapping();
				return std::pair{guard.translation_revision(), vm::backing_mapping_revision()};
			};
			const auto initial_mapping = mapping_stamp();
			const auto& textures = m_ctx->register_state->fragment_textures;
			const auto& vertex_textures = m_ctx->register_state->vertex_textures;
			constexpr u64 max_snapshot_bytes = 32ull * 1024 * 1024;
			u64 total = 0;
			for (u32 i = 0; i < textures.size(); ++i)
				if (fragment_guest_snapshots & (1u << i))
					total += u64(textures[i].width()) * textures[i].height() * tiled_draw_texture_word(textures[i].format());
			for (u32 i = 0; i < vertex_textures.size(); ++i)
				if (vertex_guest_snapshots & (1u << i))
					total += u64(vertex_textures[i].width()) * vertex_textures[i].height() *
						tiled_draw_texture_word(vertex_textures[i].format(), true);
			if (total > max_snapshot_bytes)
				fmt::throw_exception("D3D12 tiled draw exceeds the texture snapshot budget");
			for (u32 i = 0; i < textures.size(); ++i)
			{
				if (!(fragment_guest_snapshots & (1u << i)))
					continue;
				const auto& texture = textures[i];
				const u32 address = rsx::get_address(m_ctx, texture.offset(), texture.location());
				tiled_draw_snapshots[i] = texture.location() == CELL_GCM_LOCATION_MAIN
					? snapshot_tiled_draw_main_texture(texture, address)
					: snapshot_tiled_draw_local_texture(texture, address, mixed_local);
			}
			for (u32 i = 0; i < vertex_textures.size(); ++i)
			{
				if (!(vertex_guest_snapshots & (1u << i)))
					continue;
				const auto& texture = vertex_textures[i];
				const u32 address = rsx::get_address(m_ctx, texture.offset(), texture.location());
				tiled_draw_vertex_snapshots[i] = texture.location() == CELL_GCM_LOCATION_MAIN
					? snapshot_tiled_draw_main_texture(texture, address)
					: snapshot_tiled_draw_local_texture(texture, address, mixed_local);
			}
			if (mapping_stamp() != initial_mapping)
				fmt::throw_exception("D3D12 tiled draw texture mappings changed during snapshot staging");
		}
		catch (...)
		{
			// Nothing from this draw was emitted. Retire the clean
			// claims rather than leaving a failed sampler's lease live.
			if (!flush_and_retire_tiled_attachment())
				fmt::throw_exception("D3D12 could not release the tiled pair after a failed texture snapshot");
			throw;
		}
	}
	static const bool ordinary_local_tile_texture = []
	{
		const auto* value = std::getenv("RSX_D3D12_ORDINARY_LOCAL_TILE_TEXTURE");
		return value && value[0] == '1' && !value[1];
	}();
	static const bool ordinary_adjacent_local_tiles = []
	{
		const auto* value = std::getenv("RSX_D3D12_ORDINARY_LOCAL_TILE_TEXTURE_ADJACENT");
		return value && value[0] == '1' && !value[1];
	}();
	static const bool ordinary_local_vertex_tile = []
	{
		const auto* value = std::getenv("RSX_D3D12_ORDINARY_LOCAL_VERTEX_TILE_TEXTURE");
		return value && value[0] == '1' && !value[1];
	}();
	static const bool ordinary_local_tile_batch = []
	{
		const auto* value = std::getenv("RSX_D3D12_ORDINARY_LOCAL_TILE_TEXTURE_BATCH");
		return value && value[0] == '1' && !value[1];
	}();
	static const bool ordinary_local_float4_tile = []
	{
		const auto* value = std::getenv("RSX_D3D12_ORDINARY_LOCAL_VERTEX_FLOAT4_TILE_TEXTURE");
		return value && value[0] == '1' && !value[1];
	}();
	static const bool ordinary_main_tile_texture = []
	{
		const auto* value = std::getenv("RSX_D3D12_ORDINARY_MAIN_TILE_TEXTURE");
		return value && value[0] == '1' && !value[1];
	}();
	const auto ordinary_texture_mapping_stamp = [this]
	{
		const auto mapping = m_ctx->rsxthr->read_tile_mapping();
		return std::pair{mapping.translation_revision(), vm::backing_mapping_revision()};
	};
	std::optional<std::pair<u64, u64>> ordinary_texture_layout_stamp;
	if ((ordinary_local_tile_texture || ordinary_main_tile_texture) && !has_tiled_attachment() &&
		!surface_cache().m_shared_draw_color_count && !surface_cache().m_shared_guest_clear)
	{
		// Stage private tiled sources across both shader banks
		// before alias publication or descriptor writes. The same
		// count and memory budget apply regardless of shader stage.
		const u32 source_limit = ordinary_local_tile_batch ? 4 : 1;
		constexpr u64 byte_limit = 32ull * 1024 * 1024;
		u32 staged_count = 0;
		u64 staged_bytes = 0;
		bool classified_layout = false;
		const auto& fw = *m_ctx->rsxthr;
		const auto initial = ordinary_texture_mapping_stamp();
		const auto stage_sources = [&](const auto& textures, u32 referenced, u32& staged_mask,
			auto& snapshots, bool vertex_bank)
		{
			for (u32 i = 0; i < textures.size(); ++i)
			{
				const u32 bit = 1u << i;
				const auto& texture = textures[i];
				if (!(referenced & bit) || !texture.enabled())
					continue;
				const u32 format = texture.format() & ~(CELL_GCM_TEXTURE_LN | CELL_GCM_TEXTURE_UN);
				const bool main = texture.location() == CELL_GCM_LOCATION_MAIN;
				const bool local = texture.location() == CELL_GCM_LOCATION_LOCAL;
				if (!(main && ordinary_main_tile_texture && !vertex_bank) &&
					!(local && ordinary_local_tile_texture && (!vertex_bank || ordinary_local_vertex_tile)))
					continue;
				const u32 word = tiled_draw_texture_word(texture.format(), vertex_bank);
				if (!word || (vertex_bank && format != CELL_GCM_TEXTURE_X32_FLOAT &&
					(!ordinary_local_float4_tile || format != CELL_GCM_TEXTURE_W32_Z32_Y32_X32_FLOAT)))
					continue;
				const u32 address = rsx::get_address(m_ctx, texture.offset(), texture.location());
				// This MAIN path validates the complete IO window, not
				// just the initial page. Keep the existing one-page
				// restriction for unrelated legacy staging paths.
				const u32 bytes = linear_2d_guest_span(texture, address, false, main);
				if (!bytes)
					continue; // no change for layouts outside this opt-in
				const auto range = utils::address_range32::start_length(address, bytes);
				classified_layout = true;
				bool linear = false;
				{
					const auto mapping = fw.read_tile_mapping();
					linear = main ? mapping.matches_unowned_linear_main_range(texture.offset(), range)
						: mapping.matches_linear_local_range(texture.offset(), range);
				}
				if (linear)
					continue;
				// Keep the guest format's word size. Byte order and
				// swizzle belong to the shared upload, not the snapshot.
				const rsx::surface_row_span rows{texture.pitch(), u32(texture.width()) * word, texture.height()};
				const u64 packed_bytes = rows.packed_bytes();
				if (staged_count == source_limit || packed_bytes > byte_limit - staged_bytes ||
					bytes > byte_limit || !fw.is_current_thread() ||
					!m_cpu_access_queue.can_read_protected_guest_baseline() ||
					!m_guest_pages.surface_hits(address, bytes).empty() ||
					surface_cache().get_texture_from_render_target_if_applicable(address) ||
					surface_cache().get_texture_from_depth_stencil_if_applicable(address) ||
					(local && !verify_linear_2d_guest_layout(texture, address, bytes, true)))
					fmt::throw_exception("D3D12 ordinary draw tile texture exceeds its budget or is not private");
				auto& dense = snapshots[i];
				if (main)
				{
					// The existing MAIN gather checks the tile envelope,
					// reservations and private backing. No raw fallback.
					dense = snapshot_ordinary_main_tile_texture(m_ctx->register_state->fragment_textures[i], address);
					if (dense.size() != packed_bytes)
						fmt::throw_exception("D3D12 ordinary draw MAIN texture has no proven tiled snapshot");
				}
				else
				{
					dense.resize(packed_bytes);
					if (!d3d12::snapshot_unowned_local_rows(fw, texture.offset(), address, rows,
						d3d12::local_snapshot_extent::full_pitch, true, ordinary_adjacent_local_tiles, dense))
						fmt::throw_exception("D3D12 ordinary draw LOCAL texture is not CPU-transparent");
				}
				staged_mask |= bit;
				staged_bytes += packed_bytes;
				++staged_count;
			}
		};
		stage_sources(m_ctx->register_state->fragment_textures, m_ctx->program.fp_metadata.referenced_textures_mask,
			fragment_guest_snapshots, tiled_draw_snapshots, false);
		if (ordinary_local_vertex_tile)
			stage_sources(m_ctx->register_state->vertex_textures, m_ctx->program.vp_metadata.referenced_textures_mask,
				vertex_guest_snapshots, tiled_draw_vertex_snapshots, true);
		if (classified_layout)
		{
			// A decision to leave a proven linear source on the normal
			// upload path also depends on its mapping not changing.
			if (ordinary_texture_mapping_stamp() != initial)
				fmt::throw_exception("D3D12 ordinary draw texture mapping changed during staging");
			ordinary_texture_layout_stamp = initial;
		}
	}
	const auto disjoint_writes = surface_cache().m_byte_disjoint_color_writes;
	const u8 shared_draw_color_count = surface_cache().m_shared_draw_color_count;
	std::vector<u64> stale_shared_draw_views;
	if (shared_draw_color_count)
	{
		const auto& prop = m_current_pipeline_properties;
		const u8 zeta = surface_cache().m_byte_disjoint_zeta;
		const auto& ds = prop.DepthStencil;
		const bool color_blocked_by_tests = zeta &&
			((ds.DepthEnable && ds.DepthFunc == D3D12_COMPARISON_FUNC_NEVER) || native_stencil_blocks_color(ds));
		const bool stencil_compare_reads = ds.StencilEnable && (d3d12::comparison_reads_old(ds.FrontFace.StencilFunc) ||
			d3d12::comparison_reads_old(ds.BackFace.StencilFunc));
		const bool depth_compare_reads = ds.DepthEnable && d3d12::comparison_reads_old(ds.DepthFunc);
		const bool z16 = d3d12::shared_zeta_is_16bit(m_framebuffer_layout.depth_format);
		const u8 native_zeta_reads = (ds.DepthEnable ? (z16 ? 0x3 : 0x7) : 0) | (ds.StencilEnable ? 0x8 : 0);
		const u8 color_count = shared_draw_color_count;
		const UINT shared_samples = rsx::d3d12_sample_count(m_framebuffer_layout.aa_mode);
		bool compatible_views = prop.numMRT == color_count && prop.SampleCount == shared_samples &&
			color_blocked_by_tests == surface_cache().m_shared_color_blocked_by_tests &&
			(color_count == 1 || prop.Blend.IndependentBlendEnable) &&
			(zeta ? native_zeta_reads == zeta &&
				depth_compare_reads == surface_cache().m_shared_depth_compare_reads &&
				stencil_compare_reads == surface_cache().m_shared_stencil_compare_reads &&
				native_guest_zeta_writes(ds, true).byte_lanes(z16) == surface_cache().m_byte_disjoint_zeta_writes &&
				(!ds.StencilEnable || (ds.StencilReadMask == surface_cache().m_shared_stencil_read_mask &&
					ds.StencilWriteMask == m_ctx->register_state->stencil_mask() &&
					d3d12::native_stencil_op_read_mask(ds) == surface_cache().m_shared_stencil_op_read_mask))
				: color_count >= 2);
		const auto format = m_framebuffer_layout.color_format;
		for (u8 slot = 0; slot < color_count; ++slot)
		{
			const auto& target = prop.Blend.RenderTarget[slot];
			const u8 planned_reads = (surface_cache().m_shared_draw_blend_mask & (1u << slot))
				? d3d12::shared_guest_blend_read_channels(format, *m_ctx->register_state, disjoint_writes[slot]) : 0;
			const u8 native_reads = d3d12::shared_native_blend_read_channels(format, target, disjoint_writes[slot]);
			compatible_views &= (color_blocked_by_tests ? 0 : d3d12::stored_color_write_mask(m_framebuffer_layout.color_format,
				target.RenderTargetWriteMask)) == disjoint_writes[slot] &&
				(bool(target.BlendEnable) == bool(surface_cache().m_shared_draw_blend_mask & (1u << slot))) &&
				!target.LogicOpEnable && (native_reads & ~planned_reads) == 0;
		}
		if (!compatible_views)
			fmt::throw_exception("D3D12 shared draw requires the proven native write masks and blend enables, without logic ops");
		const u8 count = color_count + (zeta != 0);
		std::array<std::pair<u32, rsx::surface_row_span>, 5> group_grids{};
		std::array<u64, 5> group_keys{};
		std::array<surface_writeback_plan, 5> publication{};
		u8 publish_count = 0;
		const auto& clip = m_ctx->draw_state.scissor;
		D3D12_RECT shared_scissor{clip.x1, clip.y1, clip.x2, clip.y2};
		if (auto* image = active_framebuffer())
		{
			const auto desc = image->GetDesc();
			shared_scissor = d3d12::scaled_rect(shared_scissor, d3d12::guest_size(image), {UINT(desc.Width), desc.Height});
		}
		for (u8 slot = 0; slot < count; ++slot)
		{
			const bool depth = zeta && slot == color_count;
			const u8 guest_slot = depth ? 0 : surface_cache().m_shared_draw_guest_slots[slot];
			auto* image = depth ? surface_cache().m_bound_depth_stencil.second : surface_cache().m_bound_render_targets[guest_slot].second;
			group_keys[slot] = (1ull << 63) | reinterpret_cast<u64>(image);
			const auto watch = m_watched_surfaces.find(group_keys[slot]);
			if (!image || watch == m_watched_surfaces.end() || watch->second.needs_writeback() ||
				watch->second.shared_writeback_pending || watch->second.owner != m_ctx || watch->second.is_depth != depth)
				fmt::throw_exception("D3D12 shared draw requires current guest grids for all attachments");
			const auto& record = watch->second;
			const auto extent = d3d12::guest_size(image);
			ensure(extent.width == m_framebuffer_layout.width && extent.height == m_framebuffer_layout.height &&
				record.address == (depth ? m_framebuffer_layout.zeta_address : m_framebuffer_layout.color_addresses[guest_slot]) &&
				record.pitch == (depth ? m_framebuffer_layout.actual_zeta_pitch : m_framebuffer_layout.actual_color_pitch[guest_slot]));
			group_grids[slot] = {record.address, d3d12::guest_surface_rows(extent.width, extent.height,
				image->GetDesc().SampleDesc.Count, record.pitch, record.color, record.depth, depth)};
			ensure(group_grids[slot].second.valid());
			if (depth)
			{
				const auto desc = image->GetDesc();
				const auto guest = d3d12::guest_size(image);
				const auto writes = surface_cache().m_byte_disjoint_zeta_writes;
				const bool exact_z16f = writes && watch->second.depth == rsx::surface_depth_format2::z16_float &&
					desc.Width == guest.width && desc.Height == guest.height && d3d12::plan_raw_zeta_restore(m_device.Get(), desc).bytes != 0;
				ensure(watch->second.depth == m_framebuffer_layout.depth_format &&
					d3d12::supports_shared_guest_zeta(watch->second.depth, writes, exact_z16f) &&
					desc.Format == get_depth_stencil_typeless_surface_format(watch->second.depth) &&
					desc.Width == guest.width && desc.Height == guest.height && desc.SampleDesc.Count == shared_samples &&
					watch->second.pattern == m_active_sample_pattern &&
					(shared_samples == 1 || (watch->second.common &&
						watch->second.common->depth_pattern_matches(m_active_sample_pattern) &&
						(watch->second.depth == rsx::surface_depth_format2::z16_uint ||
						 (watch->second.depth == rsx::surface_depth_format2::z24s8_uint &&
						  !(surface_cache().m_byte_disjoint_zeta_writes & 0x7))))));
			}
			else
			{
				const auto desc = image->GetDesc();
				const auto guest = d3d12::guest_size(image);
				const auto format = watch->second.color;
				const auto bits = d3d12::shared_guest_color_authority(format, disjoint_writes[slot]);
				ensure(bits.valid() && (!disjoint_writes[slot] || bits) && desc.Format == get_color_surface_format(format) && desc.Width == guest.width &&
					desc.Height == guest.height && desc.SampleDesc.Count == shared_samples &&
					watch->second.pattern == m_active_sample_pattern);
			}
			const auto mask = depth
				? d3d12::guest_zeta_write_authority(native_guest_zeta_writes(ds, true), z16 ? 2 : 4)
				: d3d12::shared_guest_color_authority(record.color, disjoint_writes[slot]);
			if (mask)
				publication[publish_count++] = {d3d12::shared_draw_rows(record.address,
					group_grids[slot].second, extent, shared_samples, mask.word, shared_scissor), mask};
		}
		auto stale = collect_stale_shared_views(std::span<const u64>(group_keys.data(), count),
			std::span<const surface_writeback_plan>(publication.data(), publish_count));
		if (!stale)
			fmt::throw_exception("D3D12 shared draw overlaps a live or dirty surface outside its attachments");
		stale_shared_draw_views = std::move(*stale);

		// If a texture intersects any watched pages, sample an immutable
		// upload of the last committed guest bytes, not either writable view.
		// Reject ambiguous layouts before any texture/vertex upload or query.
		std::vector<u64> texture_writebacks;
		const auto prepare_texture_read = [&](const auto& texture, u32 slot, u32& guest_snapshots)
		{
			if (!texture.enabled())
				return true; // a dummy descriptor, not a guest read
			const u32 location = texture.location();
			const auto dimension = texture.get_extended_texture_dimension();
			using dimension_type = rsx::texture_dimension_extended;
			const bool line = dimension == dimension_type::texture_dimension_1d;
			const bool plane = dimension == dimension_type::texture_dimension_2d;
			const bool cube = dimension == dimension_type::texture_dimension_cubemap;
			const bool volume = dimension == dimension_type::texture_dimension_3d;
			const bool linear = (texture.format() & CELL_GCM_TEXTURE_LN) != 0;
			if ((location != CELL_GCM_LOCATION_LOCAL && location != CELL_GCM_LOCATION_MAIN) ||
				(!line && !plane && !cube && !volume) || texture.cubemap() != cube ||
				!texture.border_type() ||
				!texture.width() || !texture.height() || !texture.depth() ||
				(!volume && texture.depth() != 1) || (line && texture.height() != 1) ||
				(cube && texture.width() != texture.height()) ||
				texture.width() > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
				texture.height() > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
				(volume && (texture.width() > D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION ||
					texture.height() > D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION ||
					texture.depth() > D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION)))
				return false;

			const u8 format = texture.format() & ~(CELL_GCM_TEXTURE_LN | CELL_GCM_TEXTURE_UN);
			const u32 block_width = rsx::get_format_block_size_in_texel(format);
			const u32 block_rows = rsx::get_format_texel_rows_per_line(format);
			const bool plain = block_width == 1 && block_rows == 1;
			const bool aligned_dxt = (plane || cube) && block_width == 4 && block_rows == 4 &&
				!(texture.width() & 3) && !(texture.height() & 3);
			if (!plain && !aligned_dxt)
				return false;
			const u32 unit = rsx::get_format_block_size_in_bytes(format);
			const u32 pitch = texture.pitch();
			const auto pow2 = [](u32 value) { return value && !(value & (value - 1)); };
			if (!unit || (linear
				? pitch < rsx::get_format_packed_pitch(format, texture.width()) || pitch % unit
				: !pow2(texture.width()) || !pow2(texture.height()) || !pow2(texture.depth())))
				return false;
			const u32 offset = texture.offset();
			const u16 levels = texture.get_exact_mipmap_count();
			const u16 layers = cube ? 6 : 1;
			u64 face_bytes = 0;
			u32 width = texture.width(), height = texture.height(), depth = texture.depth();
			for (u16 mip = 0; mip < levels; ++mip)
			{
				const u64 row = linear ? pitch : u64(unit) * ((width + block_width - 1) / block_width);
				face_bytes += row * ((height + block_rows - 1) / block_rows) * depth;
				width = std::max(1u, width >> 1);
				height = std::max(1u, height >> 1);
				depth = std::max(1u, depth >> 1);
			}
			// Face alignment is not included in get_texture_size. Protect
			// through the end of the last face and bypass ordinary caching
			// when the hardware layout has inter-face padding.
			const u64 face_stride = !linear && cube ? (face_bytes + 127) & ~127ull : face_bytes;
			const bool padded_faces = layers > 1 && face_stride != face_bytes;
			const u64 span = face_stride * (layers - 1) + face_bytes;
			if (!span || span > UINT32_MAX || (location == CELL_GCM_LOCATION_MAIN &&
				span > 0x100000ull - (offset & 0xfffff)))
				return false; // a second I/O segment is not necessarily physically contiguous
			const u32 bytes = static_cast<u32>(span);
			if (get_texture_size(texture) != face_bytes * layers)
				return false; // the nominal size must agree before adding padding

			for (const auto& tile : m_ctx->rsxthr->snapshot_tiles())
			{
				if (!tile.bound || tile.location != location)
					continue;
				// A MAIN tile may be visible through a second I/O mapping.
				if (location == CELL_GCM_LOCATION_MAIN ||
					(u64(tile.offset) < u64(offset) + bytes && u64(offset) < u64(tile.offset) + tile.size))
					return false;
			}
			const u32 address = rsx::get_address(m_ctx, offset, location, bytes);
			if (span > (1ull << 32) - address || !vm::check_addr(address, vm::page_readable, bytes))
				return false;
			// The protection span and the common upload layout must agree
			// on every level, including rounded DXT block rows.
			const auto layouts = rsx::get_subresources_layout(m_ctx, texture);
			if (layouts.size() != u32(levels) * layers)
				return false;
			for (u32 layer = 0; layer < layers; ++layer)
			{
				u64 covered = 0;
				u32 w = texture.width(), h = texture.height(), d = texture.depth();
				for (u16 mip = 0; mip < levels; ++mip)
				{
					const auto& level = layouts[layer * levels + mip];
					const u64 row = linear ? pitch : u64(unit) * ((w + block_width - 1) / block_width);
					const u64 size = row * ((h + block_rows - 1) / block_rows) * d;
					if (covered >= face_bytes || !size || size > face_bytes - covered ||
						level.layer != layer || level.level != mip || level.data.size() != size)
						return false;
					const auto* expected = vm::_ptr<const u8>(static_cast<u32>(u64(address) + layer * face_stride + covered));
					if (level.data.data() != expected)
						return false;
					covered += size;
					w = std::max(1u, w >> 1);
					h = std::max(1u, h >> 1);
					d = std::max(1u, d >> 1);
				}
				if (covered != face_bytes)
					return false;
			}
			const auto hits = m_guest_pages.surface_hits(address, bytes);
			for (const u64 key : hits)
			{
				const auto watch = m_watched_surfaces.find(key);
				if (watch == m_watched_surfaces.end() || watch->second.shared_writeback_pending)
					return false;
				const auto& record = watch->second;
				const auto desc = record.resource->GetDesc();
				const auto samples = desc.SampleDesc.Count;
				if (record.needs_writeback() &&
					std::find(texture_writebacks.begin(), texture_writebacks.end(), key) == texture_writebacks.end())
				{
					// An unrelated owner can be committed before sampling,
					// but never change the initial bytes of a bound view.
					const auto extent = d3d12::guest_size(record.resource.Get());
					const auto pending = describe_surface_writeback(record);
					if (!pending.range.rows.valid())
						return false;
					const auto whole_byte = d3d12::guest_lane_authority(1, 1);
					const auto conflicts = [&](rsx::surface_row_span rows, u32 address)
					{
						return pending.conflicts({rows, address, 0}, whole_byte);
					};
					if (std::any_of(group_grids.begin(), group_grids.begin() + count,
						[&](const auto& binding) { return conflicts(binding.second, binding.first); }))
						return false;
					if (samples != 1)
					{
						// Only the existing exact writeback paths are safe:
						// color bytes or the standalone integer Z24S8 stencil.
						const bool exact = record.is_depth
							? pending.exact_z24s8 && !record.pending_z24s8.depth && record.pending_z24s8.stencil_mask
							: pending.exact_color;
						if ((samples != 2 && samples != 4) || desc.Width != extent.width ||
							desc.Height != extent.height || !exact)
							return false;
					}
					// Publishing a third owner cannot invalidate another
					// retained native view, even offscreen or in another
					// context. In particular don't commit two dirty owners
					// in descriptor order and let the last one win.
					for (const auto& [other_key, other] : m_watched_surfaces)
					{
						if (key == other_key) continue;
						const auto other_extent = d3d12::guest_size(other.resource.Get());
						const auto other_rows = d3d12::guest_surface_rows(other_extent.width, other_extent.height,
							other.resource->GetDesc().SampleDesc.Count, other.pitch, other.color, other.depth, other.is_depth);
						if (!other_rows.valid() || other_rows.occupied_bytes() > (1ull << 32) - other.address ||
							conflicts(other_rows, other.address))
							return false;
					}
					texture_writebacks.push_back(key);
				}
				if (samples != 1)
				{
					// Page protection rounds outward. A texture may share a
					// page without reading any expanded attachment sample.
					// Check all bytes of the texture span (including padding).
					const auto extent = d3d12::guest_size(record.resource.Get());
					const auto surface = d3d12::guest_surface_rows(extent.width, extent.height, samples,
						record.pitch, record.color, record.depth, record.is_depth);
					const rsx::surface_row_span texture_span{bytes, bytes, 1};
					if (!surface.valid() || surface.occupied_bytes() > (1ull << 32) - record.address)
						return false;
					if (surface.intersects(record.address, texture_span, address))
					{
						// Admit only an explicitly addressed linear window of
						// expanded guest samples, not a logical MSAA texture.
						// Exact-base MSAA binding and resolve remain separate.
						// This reads raw guest bytes through the ordinary A8
						// texture uploader, not a DXGI view or depth resolve.
						const bool packed_sample_words = record.is_depth
							? record.depth == rsx::surface_depth_format2::z24s8_uint && record.common &&
								record.common->depth_pattern_matches(record.pattern)
							: record.color == rsx::surface_color_format::a8r8g8b8 ||
								record.color == rsx::surface_color_format::a8b8g8r8;
						if (!plane || !linear || levels != 1 || !packed_sample_words || address <= record.address ||
							format != CELL_GCM_TEXTURE_A8R8G8B8 || unit != 4 ||
							desc.Width != extent.width || desc.Height != extent.height || (samples != 2 && samples != 4))
							return false;
						const rsx::surface_row_span requested{pitch, u32(texture.width()) * unit, texture.height()};
						if (!surface.covers_rows(record.address, requested, address, unit))
							return false;
					}
				}
			}
			for (auto* image : {surface_cache().get_texture_from_render_target_if_applicable(address),
				surface_cache().get_texture_from_depth_stencil_if_applicable(address)})
			{
				if (!image) continue;
				// Fragment coordinates were prepared using the native shape
				// for an exact-base hit; an upload must have the same shape.
				const auto key = (1ull << 63) | reinterpret_cast<u64>(image);
				const auto extent = d3d12::guest_size(image);
				if (std::find(hits.begin(), hits.end(), key) == hits.end() ||
					image->GetDesc().SampleDesc.Count != 1 ||
					(plane && (extent.width != texture.width() || extent.height != texture.height())))
					return false;
			}
			if (!hits.empty() || padded_faces)
				guest_snapshots |= 1u << slot;
			return true;
		};
		const auto prepare_set = [&](const auto& textures, u32 mask, u32 count, u32& guest_snapshots)
		{
			for (u32 slot = 0; slot < count; ++slot)
				if ((mask & (1u << slot)) && !prepare_texture_read(textures[slot], slot, guest_snapshots))
					return false;
			return (mask >> count) == 0;
		};
		if (!prepare_set(m_ctx->register_state->fragment_textures, m_ctx->program.fp_metadata.referenced_textures_mask, 16, fragment_guest_snapshots) ||
			!prepare_set(m_ctx->register_state->vertex_textures, m_ctx->program.vp_metadata.referenced_textures_mask, 4, vertex_guest_snapshots))
			fmt::throw_exception("D3D12 shared draw requires proven texture layouts backed by current guest bytes");
		// Prove every layout first, then flush before reserving any draw
		// descriptors or uploading data: readback can reset the list.
		std::vector<std::pair<u64, u32>> exact_texture_writes;
		exact_texture_writes.reserve(texture_writebacks.size());
		for (const u64 key : texture_writebacks)
		{
			const auto& record = m_watched_surfaces.at(key);
			if (!can_publish_exact_single_sample(record, describe_surface_writeback(record)))
				break;
			exact_texture_writes.emplace_back(key, record.address);
		}
		if (exact_texture_writes.size() == texture_writebacks.size())
		{
			if (!exact_texture_writes.empty() && !publish_exact_surface_batch(exact_texture_writes))
				fmt::throw_exception("D3D12 shared draw could not stage its exact texture reads");
		}
		else
		{
			// The earlier layout checks still govern this branch.
			// A mixed or multisample batch never enters the 1x helper.
			for (const u64 key : texture_writebacks)
				synchronize_surface_memory(m_watched_surfaces.at(key).address, 1, false, key);
		}
	}

	std::vector<std::pair<u64, u32>> texture_2d_writebacks;
	const auto plan_snapshot_page_writebacks = [&](const auto& hits)
	{
		// Protection is page-granular: even a producer outside the sampled
		// rows may prevent the upload from reading the page. Require exact
		// publication that cannot alter any other retained native view.
		const auto all_bits = d3d12::guest_lane_authority(1, 1);
		for (const auto key : hits)
		{
			const auto found = m_watched_surfaces.find(key);
			if (found == m_watched_surfaces.end())
				fmt::throw_exception("D3D12 texture snapshot has an unknown protected surface");
			const auto& owner = found->second;
			if (!owner.needs_writeback() && !owner.shared_writeback_pending)
				continue;
			if (std::any_of(texture_2d_writebacks.begin(), texture_2d_writebacks.end(),
				[key](const auto& scheduled) { return scheduled.first == key; }))
				continue;
			const auto plan = describe_surface_writeback(owner);
			if (!can_publish_exact_single_sample(owner, plan))
				fmt::throw_exception("D3D12 texture snapshot needs proven surface writeback");
			for (const auto& [other_key, other] : m_watched_surfaces)
			{
				if (other_key == key)
					continue;
				const auto grid = watched_grid(other);
				if (!grid.valid() || grid.occupied_bytes() > (1ull << 32) - other.address ||
					plan.conflicts({grid, other.address, 0}, all_bits))
					fmt::throw_exception("D3D12 texture snapshot writeback would stale another native view");
			}
			texture_2d_writebacks.emplace_back(key, owner.address);
		}
	};

	// A stale native view may survive target preparation if another owner
	// prevents retirement. Never sample it merely because the base matches.
	// The fragment program already used its guest shape for coordinates, so
	// substitute a RAM snapshot only when that shape is exactly unchanged.
	const auto prepare_stale_texture = [&](const auto& textures, u32 referenced, u32 count, u32& snapshots)
	{
		for (u32 slot = 0; slot < count; ++slot)
		{
			const u32 bit = 1u << slot;
			const auto& texture = textures[slot];
			if (!(referenced & bit) || (snapshots & bit) || !texture.enabled())
				continue;
			const auto dimension = texture.get_extended_texture_dimension();
			using dim = rsx::texture_dimension_extended;
			if (dimension != dim::texture_dimension_2d && dimension != dim::texture_dimension_3d)
				continue;
			const auto location = texture.location();
			const auto offset = texture.offset();
			const auto address = rsx::get_address(m_ctx, offset, location);
			auto* image = surface_cache().get_texture_from_render_target_if_applicable(address);
			if (!image && dimension == dim::texture_dimension_2d)
				image = surface_cache().get_texture_from_depth_stencil_if_applicable(address);
			if (!image)
				continue;
			const auto found = m_watched_surfaces.find((1ull << 63) | reinterpret_cast<u64>(image));
			if (found == m_watched_surfaces.end() || !found->second.blit_view_stale)
				continue;
			const auto& record = found->second;
			const auto extent = d3d12::guest_size(image);
			const auto desc = image->GetDesc();
			const auto format = texture.format() & ~(CELL_GCM_TEXTURE_LN | CELL_GCM_TEXTURE_UN);
			const bool equivalent_z16 = record.is_depth &&
				record.depth == rsx::surface_depth_format2::z16_uint && desc.Format == DXGI_FORMAT_R16_TYPELESS &&
				format == CELL_GCM_TEXTURE_DEPTH16;
			// With a valid raw D32 footprint, native Z16F restore and the
			// memory uploader both use the common E4M12 decoder and the
			// same R32_FLOAT SRV. Do not generalize to packed Z24S8.
			bool equivalent_z16f = false;
			if (record.is_depth && record.depth == rsx::surface_depth_format2::z16_float &&
				desc.Format == DXGI_FORMAT_R32_TYPELESS && format == CELL_GCM_TEXTURE_DEPTH16_FLOAT &&
				desc.SampleDesc.Count == 1 && desc.Width == extent.width && desc.Height == extent.height)
			{
				const auto raw = d3d12::plan_raw_zeta_restore(m_device.Get(), desc);
				equivalent_z16f = raw.bytes && raw.depth_word == 4 && raw.plane_count == 1;
			}
			const bool equivalent_depth = equivalent_z16 || equivalent_z16f;
			const auto length = linear_2d_guest_span(texture, address, equivalent_depth);
			if ((!equivalent_depth && !matching_linear_texture_format(record, texture.format())) ||
				record.address != address || texture.pitch() != record.pitch ||
				desc.SampleDesc.Count != 1 || extent.width != texture.width() || extent.height != texture.height() ||
				desc.Width != extent.width || desc.Height != extent.height ||
				!verify_linear_2d_guest_layout(texture, address, length))
				return false;

			// Do not publish from the stale view. A different producer
			// may only be blocking access at page granularity; it can
			// join the same batch as offset snapshots if no view is hit.
			if (record.needs_writeback() || record.shared_writeback_pending)
				return false;
			plan_snapshot_page_writebacks(m_guest_pages.surface_hits(address, length));
			snapshots |= bit;
		}
		return true;
	};
	if (!prepare_stale_texture(m_ctx->register_state->fragment_textures,
			m_ctx->program.fp_metadata.referenced_textures_mask, 16, fragment_guest_snapshots) ||
		!prepare_stale_texture(m_ctx->register_state->vertex_textures,
			m_ctx->program.vp_metadata.referenced_textures_mask, 4, vertex_guest_snapshots))
		fmt::throw_exception("D3D12 stale texture alias requires a proven guest snapshot");

	std::chrono::time_point<steady_clock> vertex_index_duration_start = steady_clock::now();
	const size_t texture_count = std::get<2>(m_current_pso);
	// A 2D attachment cannot be exposed as a 1D/3D/cube SRV. Materialize
	// overlapping GPU writes before taking any per-draw upload/descriptor
	// offsets: synchronous readback may retire and reset the command list.
	std::vector<std::pair<u32, u32>> texture_ram_reads;
	const auto plan_linear_2d_snapshot = [&](const auto& texture, u32 address)
	{
		// Here no exact-base native SRV was selected: use the regular
		// guest texture representation after publishing exact producers.
		const auto format = texture.format() & ~(CELL_GCM_TEXTURE_LN | CELL_GCM_TEXTURE_UN);
		const bool depth_words = format == CELL_GCM_TEXTURE_DEPTH16 || format == CELL_GCM_TEXTURE_DEPTH24_D8 ||
			format == CELL_GCM_TEXTURE_DEPTH16_FLOAT || format == CELL_GCM_TEXTURE_DEPTH24_D8_FLOAT;
		// Decode floating Z only in the ordinary texture uploader. The
		// writeback still has to provide exact guest words (or bit lanes),
		// so this does not authorize a lossy native depth publication.
		const auto length = linear_2d_guest_span(texture, address, depth_words);
		if (!length)
			return false;
		const auto hits = m_guest_pages.surface_hits(address, length);
		// Do not build a common upload layout on an ordinary cache hit.
		if (std::none_of(hits.begin(), hits.end(), [&](u64 key)
			{
				const auto& owner = m_watched_surfaces.at(key);
				return owner.needs_writeback() || owner.shared_writeback_pending;
			}) || !verify_linear_2d_guest_layout(texture, address, length))
			return false;
		plan_snapshot_page_writebacks(hits);
		return true;
	};
	const auto plan_texture_alias_read = [&](const auto& texture, u32 slot, u32& snapshots)
	{
		if (!texture.enabled() || !texture.width() || !texture.height()) return;
		if (m_watched_surfaces.empty() &&
			texture.get_extended_texture_dimension() == rsx::texture_dimension_extended::texture_dimension_2d)
			return;
		const u32 address = rsx::get_address(m_ctx, texture.offset(), texture.location());
		if (texture.get_extended_texture_dimension() == rsx::texture_dimension_extended::texture_dimension_2d)
		{
			// Match upload_texture_bank's priority exactly: an RTV takes
			// precedence over a DSV at the same guest base.
			auto* image = surface_cache().get_texture_from_render_target_if_applicable(address);
			if (!image)
				image = surface_cache().get_texture_from_depth_stencil_if_applicable(address);
			if (image)
			{
				const auto key = (1ull << 63) | reinterpret_cast<u64>(image);
				const auto watch = m_watched_surfaces.find(key);
				// Sampler addressing may reach past the nominal texture
				// size. Protect the whole native view, but not row padding.
				if (watch != m_watched_surfaces.end() &&
					native_texture_read_conflicts(key, watch->second.address, watched_grid(watch->second)))
					fmt::throw_exception("D3D12 2D alias overlaps unresolved or foreign pending guest writes");
			}
			else if (plan_linear_2d_snapshot(texture, address))
				snapshots |= 1u << slot;
			else if (m_has_detached_dirty_surfaces)
				texture_ram_reads.emplace_back(address, get_texture_size(texture));
			return;
		}
		if (texture.get_extended_texture_dimension() == rsx::texture_dimension_extended::texture_dimension_3d &&
			texture.border_type() && (texture.format() & CELL_GCM_TEXTURE_LN) &&
			(texture.format() & ~(CELL_GCM_TEXTURE_LN | CELL_GCM_TEXTURE_UN)) == CELL_GCM_TEXTURE_A8R8G8B8 &&
			texture.get_exact_mipmap_count() == 1)
		{
			if (auto* image = volume_alias_source(address, texture.width(), texture.height(), texture.depth(), texture.pitch()))
			{
				// This alias copies the first height*depth physical rows.
				// Check exactly that region, including owners at different
				// base addresses. A disjoint write outside those rows does
				// not require sacrificing the native volume read.
				const rsx::surface_row_span rows{texture.pitch(), u32(texture.width()) * 4u,
					u32(texture.height()) * texture.depth()};
				const auto source_key = (1ull << 63) | reinterpret_cast<u64>(image);
				if (native_texture_read_conflicts(source_key, address, rows))
					fmt::throw_exception("D3D12 volume alias overlaps unresolved or foreign pending guest writes");
				return;
			}
		}
		if (m_has_detached_dirty_surfaces)
		{
			texture_ram_reads.emplace_back(address, get_texture_size(texture));
			return;
		}
		if (surface_cache().get_texture_from_render_target_if_applicable(address) ||
			surface_cache().get_texture_from_depth_stencil_if_applicable(address))
        {
            d3d12::profile::alias(address,texture.format()&~(CELL_GCM_TEXTURE_LN|CELL_GCM_TEXTURE_UN),static_cast<unsigned>(texture.get_extended_texture_dimension()),texture.width(),texture.height(),texture.get_exact_mipmap_count(),!(texture.format()&CELL_GCM_TEXTURE_LN));
			texture_ram_reads.emplace_back(address, get_texture_size(texture));
        }
	};
	// Walk the same slot space as the descriptor uploader. A sparse
	// referenced mask is not bounded by the number of active textures.
	for (u32 i = 0; i < 16; ++i)
		if ((m_ctx->program.fp_metadata.referenced_textures_mask & ~fragment_guest_snapshots) & (1u << i))
			plan_texture_alias_read(m_ctx->register_state->fragment_textures[i], i, fragment_guest_snapshots);
	if (m_ctx->program.vp_metadata.referenced_textures_mask)
		for (u32 i=0; i<4; ++i)
			if ((m_ctx->program.vp_metadata.referenced_textures_mask & ~vertex_guest_snapshots) & (1u << i))
				plan_texture_alias_read(m_ctx->register_state->vertex_textures[i], i, vertex_guest_snapshots);

	// Validate every native source before any RAM readback can clear an
	// owner's pending mask. Descriptor allocation must happen last.
	if (!texture_2d_writebacks.empty() && !publish_exact_surface_batch(texture_2d_writebacks))
		fmt::throw_exception("D3D12 texture snapshot could not stage its exact writeback batch");
	for (const auto& [address, length] : texture_ram_reads)
		if (length)
			synchronize_surface_memory(address, length, false);

	preflight_profiling.reset();
	// A draw uses one raw stream, two constant tables, 16 pixel and four vertex
	const auto vertex_upload_start = steady_clock::now();
	// textures. Reserve before capturing indices; never rewrite an in-flight heap.
	get_current_resource_storage().reserve_draw_descriptors(23, 20);
	size_t currentDescriptorIndex = get_current_resource_storage().descriptors_heap_index;

	size_t vertex_count;
	bool indexed_draw;
	std::vector<D3D12_SHADER_RESOURCE_VIEW_DESC> vertex_buffer_views;
	std::tie(indexed_draw, vertex_count, vertex_buffer_views) = upload_and_set_vertex_index_data(get_current_resource_storage().command_list.Get());
	const auto vertex_upload_end = steady_clock::now();
	m_timers.vertex_upload_duration += std::chrono::duration_cast<std::chrono::microseconds>(vertex_upload_end - vertex_upload_start).count();
	if (!vertex_count) return;
    // Script-only reproduction of a synchronous surface readback between the
    // early index upload and the draw. The final binding must survive this reset.
    static const std::string probe_path=[] {const char* root=std::getenv("RPCS3_XBOX_TEST_ROOT");return root?std::string(root)+"/recording-reset-probe":std::string();}();
    static bool reset_probe=!probe_path.empty()&&fs::is_file(probe_path);
    if(indexed_draw&&reset_probe)
    {
        reset_probe=false;fs::remove_file(probe_path);
        auto& recording=get_current_resource_storage();recording.close("scripted_upload_flush");
        recording.execute(m_command_queue.Get());wait_for_command_queue(m_device.Get(),m_command_queue.Get());
        recording.set_new_command_list(true);
        d3d12::set_sample_positions(m_device.Get(),recording.command_list.Get(),m_active_sample_pattern);
        rsx_log.success("RECORDING_UPLOAD_RESET_PROBE: list reset after index upload; final draw must restore bindings");
    }


	// Readback for another texture and vertex/index upload can run
	// between capture and descriptor setup. Refuse a stale mapping
	// before publishing any descriptor for the captured draw.
	if (ordinary_texture_layout_stamp && ordinary_texture_mapping_stamp() != *ordinary_texture_layout_stamp)
		fmt::throw_exception("D3D12 ordinary draw tiled snapshot mapping changed before upload");
	UINT vertex_buffer_count = static_cast<UINT>(vertex_buffer_views.size());
	if (m_scene_capture.active() && m_scene_start_time == 0)
    {
		m_scene_start_time = std::chrono::duration<double>(steady_clock::now().time_since_epoch()).count();
        m_scene_submission_epoch=m_submission_epoch;
    }
	m_scene_capture.begin_draw();
	m_pending_motion_constants.reset();
    m_pending_jitter_bank={};
	upload_textures(get_current_resource_storage().command_list.Get(), 16, fragment_guest_snapshots,
		std::span<const std::vector<std::byte>>(tiled_draw_snapshots));
	upload_vertex_textures(get_current_resource_storage().command_list.Get(), vertex_guest_snapshots,
		std::span<const std::vector<std::byte>>(tiled_draw_vertex_snapshots));
	m_timers.texture_upload_duration += std::chrono::duration_cast<std::chrono::microseconds>(steady_clock::now() - vertex_upload_end).count();

    capture_temporal_boundary(indexed_draw);

	std::chrono::time_point<steady_clock> vertex_index_duration_end = steady_clock::now();
	m_timers.vertex_index_duration += std::chrono::duration_cast<std::chrono::microseconds>(vertex_index_duration_end - vertex_index_duration_start).count();


    d3d12::profile::scope binding_profile(d3d12::profile::draw_bindings);
    const auto fragment_constant_view=upload_fragment_shader_constants();
    upload_and_bind_scale_offset_matrix(currentDescriptorIndex+vertex_buffer_views.size(), vertex_guest_snapshots);
    upload_and_bind_vertex_shader_constants(currentDescriptorIndex+1+vertex_buffer_views.size());
	// Switching descriptor heaps invalidates root tables. Switch before binding
	// any tables, and never overwrite descriptors still referenced by the GPU.
	auto& storage = get_current_resource_storage();
	ID3D12DescriptorHeap* draw_heaps[] = {storage.descriptors_heap.Get(),
		storage.sampler_descriptor_heap[storage.sampler_descriptors_heap_index].Get()};
	storage.command_list->SetDescriptorHeaps(2, draw_heaps);
    auto bind_table=[&](u32 slot,D3D12_GPU_DESCRIPTOR_HANDLE handle)
    {storage.trace.root(slot,handle.ptr);storage.command_list->SetGraphicsRootDescriptorTable(slot,handle);};
    storage.trace.root_signature();
	get_current_resource_storage().command_list->SetGraphicsRootSignature(m_shared_root_signature.Get());
	get_current_resource_storage().command_list->OMSetStencilRef(m_ctx->register_state->stencil_func_ref());

	std::chrono::time_point<steady_clock> constants_duration_start = steady_clock::now();

	INT offset = 0;
	for (const auto view : vertex_buffer_views)
	{
		m_device->CreateShaderResourceView(vertex_state().bound.Get(), &view,
			CD3DX12_CPU_DESCRIPTOR_HANDLE(get_current_resource_storage().descriptors_heap->GetCPUDescriptorHandleForHeapStart())
				.Offset((INT)currentDescriptorIndex + offset++, m_descriptor_stride_srv_cbv_uav));
	}
	// Bind vertex buffer
	bind_table(VERTEX_BUFFERS_SLOT,
		CD3DX12_GPU_DESCRIPTOR_HANDLE(get_current_resource_storage().descriptors_heap->GetGPUDescriptorHandleForHeapStart())
		.Offset((INT)currentDescriptorIndex, m_descriptor_stride_srv_cbv_uav)
		);

	// Constants

	storage.trace.root(FRAGMENT_CONSTANT_BUFFERS_SLOT,fragment_constant_view.BufferLocation);
	get_current_resource_storage().command_list->SetGraphicsRootConstantBufferView(FRAGMENT_CONSTANT_BUFFERS_SLOT, fragment_constant_view.BufferLocation);


	bind_table(SCALE_OFFSET_SLOT,
		CD3DX12_GPU_DESCRIPTOR_HANDLE(get_current_resource_storage().descriptors_heap->GetGPUDescriptorHandleForHeapStart())
		.Offset((INT)currentDescriptorIndex + vertex_buffer_count, m_descriptor_stride_srv_cbv_uav)
		);

	// Always bind constants after a new command list/root signature. A cached
	// descriptor alone does not restore D3D12 root bindings.
	{
		m_current_transform_constants_buffer_descriptor_id = (u32)currentDescriptorIndex + 1 + vertex_buffer_count;

		bind_table(VERTEX_CONSTANT_BUFFERS_SLOT,
			CD3DX12_GPU_DESCRIPTOR_HANDLE(get_current_resource_storage().descriptors_heap->GetGPUDescriptorHandleForHeapStart())
			.Offset(m_current_transform_constants_buffer_descriptor_id, m_descriptor_stride_srv_cbv_uav)
			);
	}

	m_ctx->graphics_state &= ~rsx::pipeline_state::memory_barrier_bits;

	std::chrono::time_point<steady_clock> constants_duration_end = steady_clock::now();
	m_timers.constants_duration += std::chrono::duration_cast<std::chrono::microseconds>(constants_duration_end - constants_duration_start).count();

	// DRED auto-breadcrumb with a readable marker text before the draw, so a
	// device-removal history names the failing draw context (ps3recomp's
	// dred_mark; only emitted when debug output is enabled).
	if (d3d12::diagnostics::active())
	{
		const std::string marker = fmt::format("draw topo=%u texs=%u", static_cast<u32>(m_ctx->register_state->current_draw_clause.primitive), static_cast<u32>(texture_count));
		d3d12::diagnostics::mark(get_current_resource_storage().command_list.Get(), marker.c_str());
	}

	get_current_resource_storage().recorded_objects.hold(std::get<0>(m_current_pso).Get());
	get_current_resource_storage().command_list->SetPipelineState(std::get<0>(m_current_pso).Get());

	std::chrono::time_point<steady_clock> texture_duration_start = steady_clock::now();

    const auto sampler_bank=d3d12::select_sampler_bank(storage.sampler_descriptor_heap[storage.sampler_descriptors_heap_index].Get(),storage.current_sampler_index);
	get_current_resource_storage().descriptors_heap_index += 2 + vertex_buffer_count;
    const auto texture_bank=d3d12::select_texture_bank(storage.descriptors_heap.Get(),storage.descriptors_heap_index);
	{ // All 16 entries declared by the shared root signature are initialized.

		if(texture_bank.copy)m_device->CopyDescriptorsSimple(16,
			CD3DX12_CPU_DESCRIPTOR_HANDLE(get_current_resource_storage().descriptors_heap->GetCPUDescriptorHandleForHeapStart())
				.Offset((UINT)texture_bank.offset, m_descriptor_stride_srv_cbv_uav),
			CD3DX12_CPU_DESCRIPTOR_HANDLE(m_current_texture_descriptors->GetCPUDescriptorHandleForHeapStart()),
			D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV
			);

		if(sampler_bank.copy)m_device->CopyDescriptorsSimple(16,
			CD3DX12_CPU_DESCRIPTOR_HANDLE(get_current_resource_storage().sampler_descriptor_heap[get_current_resource_storage().sampler_descriptors_heap_index]->GetCPUDescriptorHandleForHeapStart())
				.Offset((UINT)sampler_bank.offset, m_descriptor_stride_samplers),
			CD3DX12_CPU_DESCRIPTOR_HANDLE(m_current_sampler_descriptors->GetCPUDescriptorHandleForHeapStart()),
			D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER
			);

		bind_table(TEXTURES_SLOT,
			CD3DX12_GPU_DESCRIPTOR_HANDLE(get_current_resource_storage().descriptors_heap->GetGPUDescriptorHandleForHeapStart())
			.Offset((INT)texture_bank.offset, m_descriptor_stride_srv_cbv_uav)
			);
		bind_table(SAMPLERS_SLOT,
			CD3DX12_GPU_DESCRIPTOR_HANDLE(get_current_resource_storage().sampler_descriptor_heap[get_current_resource_storage().sampler_descriptors_heap_index]->GetGPUDescriptorHandleForHeapStart())
			.Offset((INT)sampler_bank.offset, m_descriptor_stride_samplers)
			);

	}

	{ // Bind all four vertex slots, including legal null descriptors.
		auto& storage = get_current_resource_storage();
		if(texture_bank.copy)m_device->CopyDescriptorsSimple(4,
			CD3DX12_CPU_DESCRIPTOR_HANDLE(storage.descriptors_heap->GetCPUDescriptorHandleForHeapStart(),
				static_cast<INT>(texture_bank.offset+16), m_descriptor_stride_srv_cbv_uav),
			m_current_vertex_texture_descriptors->GetCPUDescriptorHandleForHeapStart(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		if(sampler_bank.copy)m_device->CopyDescriptorsSimple(4,
			CD3DX12_CPU_DESCRIPTOR_HANDLE(storage.sampler_descriptor_heap[storage.sampler_descriptors_heap_index]->GetCPUDescriptorHandleForHeapStart(),
				static_cast<INT>(sampler_bank.offset+16), m_descriptor_stride_samplers),
			m_current_vertex_sampler_descriptors->GetCPUDescriptorHandleForHeapStart(), D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
		bind_table(VERTEX_TEXTURES_SLOT,
			CD3DX12_GPU_DESCRIPTOR_HANDLE(storage.descriptors_heap->GetGPUDescriptorHandleForHeapStart(),
				static_cast<INT>(texture_bank.offset+16), m_descriptor_stride_srv_cbv_uav));
		bind_table(VERTEX_SAMPLERS_SLOT,
			CD3DX12_GPU_DESCRIPTOR_HANDLE(storage.sampler_descriptor_heap[storage.sampler_descriptors_heap_index]->GetGPUDescriptorHandleForHeapStart(),
				static_cast<INT>(sampler_bank.offset+16), m_descriptor_stride_samplers));
		if(texture_bank.copy)
        {
            storage.descriptors_heap_index+=20;
            d3d12::commit_texture_bank(storage.descriptors_heap.Get(),texture_bank.offset);
        }
        if(sampler_bank.copy)
        {
            storage.current_sampler_index+=20;
            d3d12::commit_sampler_bank(storage.sampler_descriptor_heap[storage.sampler_descriptors_heap_index].Get(),sampler_bank.offset);
        }
        storage.trace.note(sampler_bank.copy?"SamplerBankCopy":"SamplerBankReuse",sampler_bank.offset,storage.current_sampler_index,d3d12::sampler_epoch());
	}

	std::chrono::time_point<steady_clock> texture_duration_end = steady_clock::now();
	m_timers.texture_duration += std::chrono::duration_cast<std::chrono::microseconds>(texture_duration_end - texture_duration_start).count();
    for(unsigned slot=0;slot<4;++slot)if(auto* target=surface_cache().m_bound_render_targets[slot].second)
    {const auto desc=target->GetDesc();storage.trace.note("RenderTarget",slot,static_cast<unsigned>(desc.Format),desc.Width,desc.Height);}
    if(auto* depth=surface_cache().m_bound_depth_stencil.second)
    {const auto desc=depth->GetDesc();storage.trace.note("DepthTarget",static_cast<unsigned>(desc.Format),desc.Width,desc.Height,desc.SampleDesc.Count);}
    storage.trace.note("OMSetRenderTargets",surface_cache().m_bound_render_targets_config.second,surface_cache().current_rtts_handle.ptr,surface_cache().m_bound_depth_stencil.second?surface_cache().current_ds_handle.ptr:0);
	set_rtt_and_ds(get_current_resource_storage().command_list.Get());

	int clip_w = m_ctx->register_state->surface_clip_width();
	int clip_h = m_ctx->register_state->surface_clip_height();

	D3D12_VIEWPORT viewport =
	{
		0.f,
		0.f,
		(float)clip_w,
		(float)clip_h,
		0.f,
		1.f,
	};
    if(auto* image=active_framebuffer())
    {const auto d=image->GetDesc();const auto g=d3d12::guest_size(image);viewport.Width*=float(d.Width)/g.width;viewport.Height*=float(d.Height)/g.height;}
	get_current_resource_storage().command_list->RSSetViewports(1, &viewport);

	const auto& clip = m_ctx->draw_state.scissor;
	D3D12_RECT scissor{clip.x1, clip.y1, clip.x2, clip.y2};
    if(auto* image=active_framebuffer())
    {const auto d=image->GetDesc();scissor=d3d12::scaled_rect(scissor,d3d12::guest_size(image),{UINT(d.Width),d.Height});}
    // The tiled owner is restricted to one pass. Record the
    // very scissor sent to this list as an upper bound on guest stores.
    if (has_tiled_attachment() && !set_tiled_attachment_write_rect(scissor))
        return; // end_draw retires the clean owner
    storage.trace.note("RSSetScissorRects",scissor.left,scissor.top,scissor.right,scissor.bottom);
	get_current_resource_storage().command_list->RSSetScissorRects(1, &scissor);
	if (g_cfg.video.debug_output)
	{
		static u32 traced = 0;
		if (traced++ < 64) rsx_log.warning("D3D12 draw trace: vertices=%u indexed=%u clip=%ux%u scissor=%d,%d,%d,%d target=%x stride0=%x offset0=%x",
			static_cast<u32>(vertex_count), indexed_draw, clip_w, clip_h, scissor.left, scissor.top, scissor.right, scissor.bottom,
			surface_cache().m_bound_render_targets[0].first, vertex_state().layout[0], vertex_state().layout[1]);
	}

	get_current_resource_storage().command_list->IASetPrimitiveTopology(vertex_state().topology);
    if(indexed_draw)
    {
        storage.trace.index(vertex_state().index_view.BufferLocation,vertex_state().index_view.SizeInBytes);
        storage.command_list->IASetIndexBuffer(&vertex_state().index_view);
    }


    if (m_scene_capture.active())
    {
        unsigned count = 0, slot = 0;
        for (unsigned i = 0; i < 4; ++i) if (surface_cache().m_bound_render_targets[i].second) { ++count; slot = i; }
        // Shared aliases must use the native state proved above. Motion
        // capture can substitute the PSO and attach an additional target.
        // The donor also cannot infer which MRT carries the scene.
        if (shared_draw_color_count || count > 1 || surface_cache().m_null_color_aliases)
            m_scene_capture.invalidate();
        else if (count == 1)
        {
            unsigned mask = (m_ctx->register_state->color_mask_r(slot) ? 1 : 0) |
                (m_ctx->register_state->color_mask_g(slot) ? 2 : 0) |
                (m_ctx->register_state->color_mask_b(slot) ? 4 : 0) |
                (m_ctx->register_state->color_mask_a(slot) ? 8 : 0);
            m_scene_capture.commit(m_device.Get(),surface_cache().m_bound_render_targets[slot].second,
                surface_cache().m_bound_depth_stencil.second,m_ctx->register_state->depth_test_enabled(),
                m_ctx->register_state->depth_write_enabled(),
                (m_ctx->register_state->blend_enabled_mask() & (1u << slot)) != 0,mask);
            const bool motion_bound = record_motion_draw(slot,mask);
            if (m_object_motion_enabled && (mask & 7) && !motion_bound)
                m_incomplete_motion_targets.insert(surface_cache().m_bound_render_targets[slot].second);
        }
    }

    if(!shared_draw_color_count&&m_taa_enabled&&m_scene_capture.active())
    {
        if(m_jitter_draws.size()>=16384)m_jitter_overflow=true;
        else
        {
            d3d12::temporal::jitter_draw draw{};
            unsigned targets=0;
            for(unsigned slot=0;slot<4;++slot)if(auto* target=surface_cache().m_bound_render_targets[slot].second)
            {
                ++targets;draw.color=reinterpret_cast<std::uintptr_t>(target);
                draw.color_mask=(m_ctx->register_state->color_mask_r(slot)?1u:0u)|
                    (m_ctx->register_state->color_mask_g(slot)?2u:0u)|(m_ctx->register_state->color_mask_b(slot)?4u:0u)|
                    (m_ctx->register_state->color_mask_a(slot)?8u:0u);
            }
            if(targets>1)m_jitter_overflow=true;
            if(targets<=1&&!draw.color_mask)bind_depth_jitter_draw();
            draw.depth=reinterpret_cast<std::uintptr_t>(surface_cache().m_bound_depth_stencil.second);
            if(m_pending_jitter_bank.resource)draw.bank=m_pending_jitter_bank.resource->GetGPUVirtualAddress()+m_pending_jitter_bank.offset;
            const auto& ids=m_current_vertex_shader->vertex_constant_ids;
            draw.reads_c03=m_current_vertex_shader->vertex_constants_indexed;
            if(!draw.reads_c03)
            {
                draw.reads_c03=true;
                for(u16 c=0;c<4;++c)draw.reads_c03=draw.reads_c03&&std::find(ids.begin(),ids.end(),c)!=ids.end();
            }
            if(m_pending_motion_constants)
            {
                const auto& bank=*m_pending_motion_constants;
                std::memcpy(draw.camera.c,bank.values.data(),sizeof(draw.camera.c));
                draw.camera.zs=bank.zs;draw.camera.zo=bank.zo;std::memcpy(draw.camera.scale_offset,bank.scale_offset.data(),sizeof(draw.camera.scale_offset));
            }
            // Only a full integer viewport can establish the planner contract.
            if(viewport.TopLeftX==0&&viewport.TopLeftY==0&&viewport.Width>0&&viewport.Height>0&&
                viewport.Width<=D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION&&viewport.Height<=D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION&&
                std::floor(viewport.Width)==viewport.Width&&std::floor(viewport.Height)==viewport.Height)
            {draw.viewport_width=static_cast<unsigned>(viewport.Width);draw.viewport_height=static_cast<unsigned>(viewport.Height);}
            m_jitter_draws.push_back(draw);m_jitter_banks.push_back(m_pending_jitter_bank);
        }
    }

    d3d12::query_pool::ticket query_sample;
    if(m_active_query && !m_active_query->orphaned && m_active_query->ctx_id==m_ctx->id()){query_sample=m_query_pool.begin(storage.command_list.Get());m_queries[query_key(m_active_query)].samples.push_back(query_sample);m_temporal_prefix_tainted=true;}
    storage.trace.note("DrawPipeline",m_current_vertex_shader->id,m_current_fragment_shader->id,static_cast<unsigned>(vertex_state().topology),vertex_count);
    storage.trace.draw(indexed_draw,static_cast<unsigned>(vertex_count),static_cast<unsigned>(storage.descriptors_heap_index),static_cast<unsigned>(storage.current_sampler_index));
	get_current_resource_storage().pending_gpu_work = true;
	watch_bound_surfaces();
	if (indexed_draw)
		get_current_resource_storage().command_list->DrawIndexedInstanced((UINT)vertex_count, 1, 0, 0, 0);
	else
		get_current_resource_storage().command_list->DrawInstanced((UINT)vertex_count, 1, 0, 0);




    if(query_sample)m_query_pool.end(storage.command_list.Get(),query_sample);
	if (shared_draw_color_count)
	{
		// Keep the original view available for textures sampled by
		// this draw. Only subsequent draws need the new guest bytes.
		retire_stale_shared_views(stale_shared_draw_views);
		merge_byte_disjoint_color_aliases(scissor);
	}
	std::chrono::time_point<steady_clock> end_duration = steady_clock::now();
	m_timers.draw_calls_duration += std::chrono::duration_cast<std::chrono::microseconds>(end_duration - start_duration).count();
	m_timers.draw_calls_count++;

	if (g_cfg.video.debug_output)
	{
		get_current_resource_storage().close("debug_draw");
		get_current_resource_storage().execute(m_command_queue.Get());
		get_current_resource_storage().set_new_command_list();
	}
}

namespace
{
bool is_flip_surface_in_global_memory(rsx::surface_target color_target)
{
	switch (color_target)
	{
	case rsx::surface_target::surface_a:
	case rsx::surface_target::surface_b:
	case rsx::surface_target::surfaces_a_b:
	case rsx::surface_target::surfaces_a_b_c:
	case rsx::surface_target::surfaces_a_b_c_d:
		return true;
	case rsx::surface_target::none:
		return false;
	}
	fmt::throw_exception("Wrong color_target");
}
}

void D3D12GSRender::capture_temporal_boundary(bool indexed)
{
    if(!m_temporal_split_capture||!m_scene_capture.active()||m_temporal_prefix_tainted||m_submission_epoch!=m_scene_submission_epoch)return;
    unsigned slot=0,count=0;
    for(unsigned i=0;i<4;++i)if(surface_cache().m_bound_render_targets[i].second){slot=i;++count;}
    if(count!=1 || surface_cache().m_null_color_aliases)return;
    const auto address=surface_cache().m_bound_render_targets[slot].first;
    auto* display=surface_cache().m_bound_render_targets[slot].second;
    if (native_view_is_stale(display)) return;
    u32 width=0,height=0;
    for(const auto& buffer:m_ctx->display_buffers)
        if(buffer.width&&buffer.height&&address==rsx::get_address(m_ctx, buffer.offset,CELL_GCM_LOCATION_LOCAL))
        {width=static_cast<u32>(buffer.width);height=static_cast<u32>(buffer.height);break;}
    if(!width||!height)return;
    const unsigned mask=(m_ctx->register_state->color_mask_r(slot)?1u:0u)|
        (m_ctx->register_state->color_mask_g(slot)?2u:0u)|(m_ctx->register_state->color_mask_b(slot)?4u:0u);
    d3d12::temporal::selected_scene scene{};
    if(m_scene_capture.provisional_copy(m_device.Get(),display,mask,width,height,scene)!=d3d12::temporal::scene_status::ready)return;
    d3d12::temporal::copy_boundary boundary{};boundary.tag=scene.copy_draw;boundary.submission_epoch=m_submission_epoch;
    boundary.motion_candidates=m_motion_history.current_size();boundary.jitter_draws=m_jitter_draws.size();boundary.display=display;
    boundary.scene=m_scene_capture.resource(scene.surface.id);boundary.depth=m_scene_capture.resource(scene.depth);
    if (!boundary.scene || !boundary.depth || native_view_is_stale(boundary.scene.Get()) ||
        native_view_is_stale(boundary.depth.Get())) return;
    const auto color=boundary.scene->GetDesc(),depth=boundary.depth->GetDesc();
    if(color.SampleDesc.Count!=1||depth.SampleDesc.Count!=1||color.Width!=depth.Width||color.Height!=depth.Height)return;
    const auto motion_field=m_frame_motion_targets.find(boundary.scene.Get());
    if(motion_field!=m_frame_motion_targets.end())boundary.motion_raw=motion_field->second->raw();
    boundary.depth_state=surface_cache().m_bound_depth_stencil.second==boundary.depth.Get()?D3D12_RESOURCE_STATE_DEPTH_WRITE:D3D12_RESOURCE_STATE_GENERIC_READ;
    // Prepare metadata allocation before changing command recording ownership.
    m_temporal_boundaries.reserve(m_temporal_boundaries.size()+1);
    auto& storage=get_current_resource_storage();const auto hr=storage.split_command_list(boundary.tag);CHECK_HRESULT(hr);
    if(hr!=S_OK)return;
    m_temporal_boundaries.push_back(std::move(boundary));
    if(indexed)storage.command_list->IASetIndexBuffer(&vertex_state().index_view);
    storage.command_list->OMSetBlendFactor(m_current_blend_factor.data());
    d3d12::set_sample_positions(m_device.Get(),storage.command_list.Get(),m_active_sample_pattern);
}

void D3D12GSRender::prepare_motion_shader(const Shader* original, bool vertex, bool alpha_blended, bool depth_jitter)
{
    if (!m_scene_capture.active() || !original) return;
    const u64 key = (u64(original->id) << 2) | (vertex?(depth_jitter?3u:1u):alpha_blended?2u:0u);
    if (m_motion_shaders.contains(key)) return;
    constexpr size_t max_bytes = 64 * 1024 * 1024;
    if (m_motion_shaders.size() >= 256 || m_motion_shader_bytes >= max_bytes)
    {
        if (!m_motion_shader_limit_logged)
        { rsx_log.warning("D3D12 motion shader diagnostic cache capacity reached"); m_motion_shader_limit_logged = true; }
        return;
    }
    // A null entry remembers an unsupported/failed variant. Never replace the
    // ordinary shader, PSO, root layout or draw when diagnostics cannot build it.
    auto& entry = m_motion_shaders[key];
    try
    {
        auto source = vertex ? (depth_jitter?d3d12::temporal::jitter_vertex_source(original->content):d3d12::temporal::motion_vertex_source(original->content)) :
            d3d12::temporal::motion_fragment_source(original->content,alpha_blended);
        if (!source) { rsx_log.notice("D3D12 motion shader %u/%u has no supported variant yet",original->id,vertex); return; }
        if (source->size() > max_bytes - m_motion_shader_bytes) return;
        auto variant = std::make_unique<Shader>();
        variant->Compile(*source,original->shader_type);
        variant->FinishCompile();
        const size_t bytes = source->size() + variant->bytecode->GetBufferSize();
        if (bytes > max_bytes - m_motion_shader_bytes) return;
        variant->constant_offsets = original->constant_offsets;
        variant->m_textureCount = original->m_textureCount;
        variant->vertex_shader_input_count = original->vertex_shader_input_count;
        variant->vertex_constant_ids = original->vertex_constant_ids;
        variant->vertex_constants_indexed = original->vertex_constants_indexed;
        m_motion_shader_bytes += bytes;
        entry = std::move(variant);
    }
    catch (const std::exception& error)
    { rsx_log.warning("D3D12 motion shader diagnostic compilation failed: %s",error.what()); }
}

bool D3D12GSRender::bind_motion_draw(unsigned slot, size_t draw_id)
{
    if (m_motion_target_failed || !m_scene_capture.active()) return false;
    auto* scene = surface_cache().m_bound_render_targets[slot].second;
    if (!scene || scene->GetDesc().SampleDesc.Count != 1 || scene->GetDesc().MipLevels != 1) return false;
    if (scene->GetDesc().Format != DXGI_FORMAT_R8G8B8A8_UNORM && scene->GetDesc().Format != DXGI_FORMAT_R16G16B16A16_FLOAT) return false;
    const bool blended=m_current_pipeline_properties.Blend.RenderTarget[0].BlendEnable!=FALSE;
    if(blended)prepare_motion_shader(m_current_fragment_shader,false,true);
    const auto vertex = m_motion_shaders.find((u64(m_current_vertex_shader->id)<<2)|1);
    const auto fragment = m_motion_shaders.find((u64(m_current_fragment_shader->id)<<2)|(blended?2u:0u));
    if (vertex == m_motion_shaders.end() || fragment == m_motion_shaders.end() || !vertex->second || !fragment->second) return false;
    try
    {
        auto* base = std::get<0>(m_current_pso).Get();
        auto found = m_motion_pipeline_cache.find(base);
        if (found == m_motion_pipeline_cache.end())
        {
            if (m_motion_pipeline_cache.size() >= 256) return false;
            auto original = D3D12Traits::describe_pipeline(*m_current_vertex_shader,*m_current_fragment_shader,m_current_pipeline_properties,m_shared_root_signature.Get());
            auto desc = d3d12::temporal::motion_pipeline_desc(original,
                {vertex->second->bytecode->GetBufferPointer(),vertex->second->bytecode->GetBufferSize()},
                {fragment->second->bytecode->GetBufferPointer(),fragment->second->bytecode->GetBufferSize()});
            if (!desc) return false;
            ComPtr<ID3D12PipelineState> pipeline;
            CHECK_HRESULT(d3d12::create_with_shader_recovery(m_device.Get(),*desc,pipeline,
                vertex->second->loaded_from_disk,fragment->second->loaded_from_disk,
                [&](const auto& d,auto& output){return d3d12::pso::create_cached(m_device.Get(),&d,output);},
                [&](bool vs,D3D12_SHADER_BYTECODE& code){const auto& shader=vs?vertex->second:fragment->second;const HRESULT hr=shader->RecoverCachedBytecode();if(SUCCEEDED(hr))code={shader->bytecode->GetBufferPointer(),shader->bytecode->GetBufferSize()};return hr;}));
            found = m_motion_pipeline_cache.emplace(base,std::make_pair(ComPtr<ID3D12PipelineState>(base),pipeline)).first;
        }
        auto& storage = get_current_resource_storage();
        auto field = m_frame_motion_targets.find(scene);
        if (field == m_frame_motion_targets.end())
        {
            if (m_frame_motion_targets.size() >= 8) return false;
            constexpr u64 budget=256ull*1024*1024;
            auto targets=d3d12::temporal::create_motion_targets(m_device.Get(),scene,budget-m_frame_motion_bytes);
            storage.temporary_passes.push_back(targets); // retain before Clear or draw
            m_frame_motion_bytes+=targets->allocation_bytes();
            field=m_frame_motion_targets.emplace(scene,std::move(targets)).first;
            field->second->begin(storage.command_list.Get());
        }
        // Count both textures even across skipped flips. Re-register on each
        // draw so a completed capacity drain cannot lose a still-active field's
        // allocation accounting after resetting command-storage references.
        storage.recorded_objects.hold(field->second->raw(),field->second->allocation_bytes());
        auto match=m_motion_history.latest(m_motion_camera.prediction(),m_motion_camera.reach(m_scene_start_time));
        // Unmatched objects still stamp their ID. The final table rejects them
        // per pixel instead of inventing a previous pose or replaying colour.
        const auto& previous=match.previous?*match.previous:*m_pending_motion_constants;
        auto constants=d3d12::temporal::pack_motion_constants(*m_pending_motion_constants,previous,
            m_current_vertex_shader->vertex_constant_ids,m_current_vertex_shader->vertex_constants_indexed,::narrow<u32>(draw_id));
        const auto offset=m_buffer_data.alloc<D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT>(sizeof(constants));
        std::memcpy(m_buffer_data.map<void>(CD3DX12_RANGE(offset,offset+sizeof(constants))),&constants,sizeof(constants));
        m_buffer_data.unmap(CD3DX12_RANGE(offset,offset+sizeof(constants)));
        storage.recorded_objects.hold(found->second.second.Get());
        D3D12_CPU_DESCRIPTOR_HANDLE targets[]{surface_cache().current_rtts_handle,field->second->raw_rtv()};
        D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{m_buffer_data.get_heap()->GetGPUVirtualAddress()+offset,sizeof(constants)};
        m_device->CreateConstantBufferView(&cbv,CD3DX12_CPU_DESCRIPTOR_HANDLE(storage.descriptors_heap->GetCPUDescriptorHandleForHeapStart()).Offset(m_current_transform_constants_buffer_descriptor_id,m_descriptor_stride_srv_cbv_uav));
        storage.command_list->SetPipelineState(found->second.second.Get());
        const auto* depth=surface_cache().m_bound_depth_stencil.second?&surface_cache().current_ds_handle:nullptr;
        storage.command_list->OMSetRenderTargets(2,targets,FALSE,depth);
        m_pending_jitter_bank={m_buffer_data.get_heap(),offset};
        m_motion_emitted[draw_id]=1;
        return true;
    }
    catch(const std::exception& error)
    { m_motion_target_failed=true;rsx_log.warning("D3D12 object motion failed: %s",error.what());return false; }
}

bool D3D12GSRender::bind_depth_jitter_draw()
{
    if(!m_taa_enabled||!m_scene_capture.active()||!m_pending_motion_constants||
        !surface_cache().m_bound_depth_stencil.second||surface_cache().m_bound_depth_stencil.second->GetDesc().SampleDesc.Count!=1)return false;
    const auto& clause=m_ctx->register_state->current_draw_clause;
    if(clause.command==rsx::draw_command::inlined_array||clause.is_immediate_draw)return false;
    prepare_motion_shader(m_current_vertex_shader,true,false,true);
    const auto vertex=m_motion_shaders.find((u64(m_current_vertex_shader->id)<<2)|3);
    if(vertex==m_motion_shaders.end()||!vertex->second)return false;
    try
    {
        auto* base=std::get<0>(m_current_pso).Get();
        auto found=m_depth_jitter_pipelines.find(base);
        if(found==m_depth_jitter_pipelines.end())
        {
            if(m_depth_jitter_pipelines.size()>=128)return false;
            const auto ordinary=D3D12Traits::describe_pipeline(*m_current_vertex_shader,*m_current_fragment_shader,m_current_pipeline_properties,m_shared_root_signature.Get());
            auto desc=d3d12::temporal::jitter_depth_pipeline_desc(ordinary,
                {vertex->second->bytecode->GetBufferPointer(),vertex->second->bytecode->GetBufferSize()});
            if(!desc)return false;
            ComPtr<ID3D12PipelineState> pipeline;
            CHECK_HRESULT(d3d12::create_with_shader_recovery(m_device.Get(),*desc,pipeline,
                vertex->second->loaded_from_disk,m_current_fragment_shader->loaded_from_disk,
                [&](const auto& d,auto& output){return d3d12::pso::create_cached(m_device.Get(),&d,output);},
                [&](bool vs,D3D12_SHADER_BYTECODE& code){auto* shader=vs?vertex->second.get():m_current_fragment_shader;const HRESULT hr=shader->RecoverCachedBytecode();if(SUCCEEDED(hr))code={shader->bytecode->GetBufferPointer(),shader->bytecode->GetBufferSize()};return hr;}));
            found=m_depth_jitter_pipelines.emplace(base,std::make_pair(ComPtr<ID3D12PipelineState>(base),pipeline)).first;
        }
        const auto constants=d3d12::temporal::pack_motion_constants(*m_pending_motion_constants,*m_pending_motion_constants,
            m_current_vertex_shader->vertex_constant_ids,m_current_vertex_shader->vertex_constants_indexed);
        const auto offset=m_buffer_data.alloc<D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT>(sizeof(constants));
        std::memcpy(m_buffer_data.map<void>(CD3DX12_RANGE(offset,offset+sizeof(constants))),&constants,sizeof(constants));
        m_buffer_data.unmap(CD3DX12_RANGE(offset,offset+sizeof(constants)));
        auto& storage=get_current_resource_storage();storage.recorded_objects.hold(found->second.second.Get());
        D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{m_buffer_data.get_heap()->GetGPUVirtualAddress()+offset,sizeof(constants)};
        m_device->CreateConstantBufferView(&cbv,CD3DX12_CPU_DESCRIPTOR_HANDLE(storage.descriptors_heap->GetCPUDescriptorHandleForHeapStart()).Offset(m_current_transform_constants_buffer_descriptor_id,m_descriptor_stride_srv_cbv_uav));
        storage.command_list->SetPipelineState(found->second.second.Get());
        m_pending_jitter_bank={m_buffer_data.get_heap(),offset};return true;
    }
    catch(const std::exception& error)
    {rsx_log.warning("D3D12 depth jitter variant failed: %s",error.what());return false;}
}

bool D3D12GSRender::record_motion_draw(unsigned slot, unsigned mask)
{
    auto& regs = *m_ctx->register_state;
    const auto& clause = regs.current_draw_clause;
    const bool blended=(regs.blend_enabled_mask() & (1u << slot))!=0;
    if (!m_scene_capture.active() || !regs.depth_test_enabled() || !(mask & 7) ||
        (blended && !d3d12::temporal::motion_alpha_blend_supported(m_current_pipeline_properties.Blend.RenderTarget[0])) ||
        clause.command == rsx::draw_command::inlined_array || clause.is_immediate_draw ||
        !m_pending_motion_constants) return false;
    // Exact donor-style state identity. Address/format equality is a heuristic
    // for mesh identity, not proof that dynamic vertex bytes stayed unchanged.
    std::vector<u32> key{m_current_vertex_shader->id,m_current_fragment_shader->id,
        static_cast<u32>(clause.primitive),static_cast<u32>(clause.command),
        regs.vertex_data_base_offset(),regs.vertex_data_base_index(),
        surface_cache().m_bound_render_targets[slot].first,surface_cache().m_bound_depth_stencil.first,blended?1u:0u};
    if (clause.command == rsx::draw_command::indexed)
    { key.push_back(regs.index_array_address());key.push_back(regs.index_array_location());key.push_back(static_cast<u32>(regs.index_type())); }
    for (unsigned i=0;i<16;++i)
    {
        const auto& array=regs.vertex_arrays_info[i];
        key.push_back(array.size());
        if(!array.size())continue;
        key.push_back(i);key.push_back(array.offset());key.push_back(array.stride());
        key.push_back(static_cast<u32>(array.type()));key.push_back(array.frequency());
    }
    for(unsigned i=0;i<2;++i)
    {
        const auto& texture=regs.fragment_textures[i];
        key.push_back(texture.enabled());
        if(!texture.enabled())continue;
        key.push_back(texture.offset());key.push_back(texture.location());key.push_back(texture.format());
        key.push_back(texture.width());key.push_back(texture.height());key.push_back(texture.pitch());
    }
    const auto before = m_motion_history.current_size();
    m_motion_history.add(std::move(key),clause.get_range().first,m_pending_motion_constants,blended);
    const auto count = m_motion_history.current_size();
    if (count == before) return false;
    m_motion_emitted.resize(count+1,0);
    return m_object_motion_enabled && (mask & 7) == 7 && bind_motion_draw(slot,count);
}

void D3D12GSRender::finish_scene_capture(ID3D12Resource* display, u32 width, u32 height)
{
    if (!m_scene_capture_enabled) return;
    m_pending_jitter_patch.reset();m_pending_taa.reset();m_pending_fsr.reset();
    m_pending_taa_jitter={};m_pending_taa_jitter.previous_clip=m_previous_jitter;
    ++m_taa_sequence;
    m_temporal_elapsed_ms=m_previous_temporal_start>0&&m_scene_start_time>m_previous_temporal_start?
        static_cast<float>((m_scene_start_time-m_previous_temporal_start)*1000):16.6667f;
    m_previous_temporal_start=m_scene_start_time;
    d3d12::temporal::selected_scene selected{};
    const auto status = m_scene_capture.select(display,width,height,selected);
    rsx_log.notice("D3D12 scene capture: status=%u incomplete=%u draws=%u resources=%u scene_draws=%u camera_draw=%u",
        static_cast<u32>(status),static_cast<u32>(m_scene_capture.incomplete()),
        static_cast<u32>(m_scene_capture.draw_count()),static_cast<u32>(m_scene_capture.resource_count()),
        static_cast<u32>(selected.draw_count),static_cast<u32>(selected.camera_draw));
    m_temporal_insertion.reset();m_current_temporal_depth.reset();m_current_temporal_motion.reset();
    m_pending_temporal_boundary.reset();
    if(status==d3d12::temporal::scene_status::ready&&m_temporal_split_capture)
        m_pending_temporal_boundary=d3d12::temporal::select_copy_boundary(m_temporal_boundaries,selected,display,
            m_scene_submission_epoch,m_submission_epoch,get_current_resource_storage().segments,m_temporal_prefix_tainted);
    if(m_temporal_split_capture)rsx_log.notice("D3D12 temporal split capture: boundaries=%u selected=%u epoch=%u",
        static_cast<u32>(m_temporal_boundaries.size()),static_cast<u32>(m_pending_temporal_boundary.has_value()),
        static_cast<u32>(m_scene_submission_epoch==m_submission_epoch));
    m_temporal_boundaries.clear();
    d3d12::temporal::motion_statistics motion{};
    const bool ready = status == d3d12::temporal::scene_status::ready;
    const bool discontinuity = m_scene_capture.incomplete() || m_motion_history.overflow() || !display ||
        (status != d3d12::temporal::scene_status::no_copy && !ready);
    const auto motion_prefix=m_pending_temporal_boundary?m_pending_temporal_boundary->motion_candidates:
        d3d12::temporal::motion_history::max_draws+1;
    std::vector<d3d12::temporal::motion_match> matches;
    if (!discontinuity) matches = m_motion_history.match(m_motion_camera.prediction(),m_motion_camera.reach(m_scene_start_time),motion,motion_prefix);
    else motion.overflow = m_motion_history.overflow();
    d3d12::temporal::camera_motion camera{};
    if(discontinuity) m_motion_camera.clear();
    else if(ready && m_motion_history.has_scene(motion_prefix))
    {
        camera = m_motion_camera.advance(selected.constants,m_scene_start_time,m_motion_history.camera_step(matches));
    }
    else m_motion_camera.gap();
    rsx_log.notice("D3D12 motion capture: candidates=%u matches=%u distant=%u duplicate=%u overflow=%u measured=%u cut=%u widened=%u reproject=%u",
        static_cast<u32>(motion.candidates),static_cast<u32>(motion.matched),
        static_cast<u32>(motion.distant),static_cast<u32>(motion.duplicate),static_cast<u32>(motion.overflow),
        static_cast<u32>(camera.measured),static_cast<u32>(camera.cut),static_cast<u32>(camera.widened),static_cast<u32>(camera.reproject));
    if(m_pending_temporal_boundary && !m_temporal_depth_failed)
    {
        try
        {
            const auto& boundary=*m_pending_temporal_boundary;
            std::vector<d3d12::temporal::jitter_upload_bank> jitter_banks;
            if(m_taa_enabled&&!m_jitter_overflow&&boundary.jitter_draws<=m_jitter_draws.size())
            {
                const std::vector<d3d12::temporal::jitter_draw> draws(m_jitter_draws.begin(),m_jitter_draws.begin()+boundary.jitter_draws);
                const auto plan=d3d12::temporal::plan_jitter(selected,draws);
                for(size_t i=0;i<draws.size();++i)
                {
                    if(i<plan.eligible.size()&&plan.eligible[i])jitter_banks.push_back(m_jitter_banks[i]);
                }
                if(plan.complete)m_pending_taa_jitter.current_clip=m_jitter_sequence.sample(m_taa_sequence,selected.surface.width,selected.surface.height,true).clip;
                else jitter_banks.clear();
            }
            const auto runtime=d3d12::temporal::fidelityfx_registry().snapshot();
            const d3d12::temporal::fidelityfx_size size{selected.surface.width,selected.surface.height,
                selected.surface.width,selected.surface.height,boundary.scene->GetDesc().Format==DXGI_FORMAT_R16G16B16A16_FLOAT,selected.camera.zfar==0};
            const auto& old=m_fsr_context_size;
            const bool changed=runtime.generation!=m_fsr_runtime_generation||size.width!=old.width||size.height!=old.height||
                size.output_width!=old.output_width||size.output_height!=old.output_height||size.hdr!=old.hdr||size.infinite!=old.infinite;
            if(m_fsr_requested&&(changed||!m_fsr_context_attempted))
            {
                m_fsr_context.reset();m_fsr_context_size=size;m_fsr_runtime_generation=runtime.generation;m_fsr_context_attempted=true;
                if(runtime.runtime.available())try
                {
                    if(d3d12::temporal::fidelityfx_software_device(m_device.Get()))rsx_log.notice("D3D12 FidelityFX software adapter unsupported; using TAA");
                    else m_fsr_context=d3d12::temporal::fidelityfx_context::create(runtime.runtime,m_device.Get(),size,m_fsr_version);
                }
                catch(const std::exception& error){rsx_log.warning("D3D12 FidelityFX context unavailable, using TAA: %s",error.what());}
                else rsx_log.notice("D3D12 FidelityFX requested without a registered runtime; using TAA");
            }
            const bool use_fsr=m_fsr_requested&&m_fsr_context&&m_fsr_context->healthy();
            const auto build=[&](bool use_fsr)
            {
            std::vector<std::shared_ptr<void>> owners;
            std::vector<std::pair<ComPtr<ID3D12Resource>,u64>> allocations;
            auto depth=d3d12::temporal::create_depth_snapshot(m_device.Get(),boundary.depth.Get(),boundary.depth_state,m_temporal_depth_cache);
            d3d12::command_segment insertion;insertion.boundary=boundary.tag;
            CHECK_HRESULT(m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&insertion.allocator)));
            CHECK_HRESULT(m_device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,insertion.allocator.Get(),nullptr,IID_PPV_ARGS(&insertion.commands)));
            owners.push_back(depth);
            allocations.emplace_back(depth->copy,depth->allocation_bytes);
            d3d12::temporal::record_depth_snapshot(m_device.Get(),insertion.commands.Get(),*depth);
            std::shared_ptr<d3d12::temporal::motion_targets> motion_snapshot;
            const auto field=m_frame_motion_targets.find(boundary.scene.Get());
            if(!discontinuity&&!m_motion_target_failed&&boundary.motion_raw&&field!=m_frame_motion_targets.end()&&
                field->second->raw()==boundary.motion_raw.Get()&&
                !m_incomplete_motion_targets.contains(boundary.scene.Get()))
            {
                motion_snapshot=d3d12::temporal::create_motion_snapshot(m_device.Get(),*field->second);
                owners.push_back(motion_snapshot);
                allocations.emplace_back(ComPtr<ID3D12Resource>(motion_snapshot->allocation_identity()),motion_snapshot->allocation_bytes());
                d3d12::temporal::record_motion_snapshot(insertion.commands.Get(),*motion_snapshot);
                std::vector<u32> validity(matches.size()+1,0);
                for(size_t i=0;i<matches.size();++i)
                    if(matches[i].previous&&i+1<m_motion_emitted.size()&&m_motion_emitted[i+1])validity[i+1]=1;
                d3d12::temporal::resolve_motion_targets(m_device.Get(),insertion.commands.Get(),*motion_snapshot,camera,m_motion_gpu_pipelines,validity,m_pending_taa_jitter.current_clip);
            }
            std::shared_ptr<d3d12::temporal::taa_scene_pass> taa_pass;
            std::shared_ptr<d3d12::temporal::fidelityfx_output_frame> fsr_pass;
            if(use_fsr&&motion_snapshot)
            {
                const bool reset=m_last_temporal_backend!=2||m_last_fsr_context!=m_fsr_context||m_last_fsr_sequence+1!=m_taa_sequence||
                    m_fsr_scene_owner.Get()!=boundary.scene.Get()||!camera.reproject||camera.cut;
                auto inputs=d3d12::temporal::create_fidelityfx_inputs(m_device.Get(),boundary.scene.Get(),boundary.scene_state,
                    depth->image.Get(),motion_snapshot->image(),camera,selected.camera,m_pending_taa_jitter,reset,m_taa_pipelines,m_fsr_inputs_cache);
                d3d12::temporal::fidelityfx_dispatch_settings settings;settings.elapsed_ms=m_temporal_elapsed_ms;
                auto dispatch=d3d12::temporal::create_fidelityfx_dispatch(m_device.Get(),m_fsr_context,inputs,selected.camera,settings,&m_fsr_padding_cache);
                fsr_pass=d3d12::temporal::create_fidelityfx_output(m_device.Get(),dispatch,m_fsr_output_cache);
                owners.push_back(fsr_pass);
                allocations.emplace_back(inputs->input,inputs->allocation_bytes);
                allocations.emplace_back(dispatch->output,dispatch->allocation_bytes);
                allocations.emplace_back(fsr_pass->image,fsr_pass->allocation_bytes);
                d3d12::temporal::record_fidelityfx_inputs(m_device.Get(),insertion.commands.Get(),*inputs);
                if(d3d12::temporal::record_fidelityfx_dispatch(insertion.commands.Get(),*dispatch)!=FFX_API_RETURN_OK)
                    throw std::runtime_error("FidelityFX dispatch failed; discard insertion");
                d3d12::temporal::record_fidelityfx_output(m_device.Get(),insertion.commands.Get(),*fsr_pass);
            }
            else if(m_taa_enabled&&motion_snapshot)
            {
                m_pending_taa_identity={m_taa_sequence,selected.surface.id,0};
                auto previous=m_last_temporal_backend==1?m_taa_history.previous(m_device.Get(),boundary.scene->GetDesc(),m_pending_taa_identity,camera.reproject&&!camera.cut):ComPtr<ID3D12Resource>{};
                taa_pass=d3d12::temporal::create_taa_scene_pass(m_device.Get(),boundary.scene.Get(),boundary.scene_state,
                    depth->image.Get(),motion_snapshot->image(),previous.Get(),camera,selected.camera,{},m_taa_pipelines,m_pending_taa_jitter);
                owners.push_back(taa_pass);
                allocations.emplace_back(taa_pass->input,taa_pass->allocation_bytes);
                d3d12::temporal::record_taa_scene_pass(m_device.Get(),insertion.commands.Get(),*taa_pass);
            }
            CHECK_HRESULT(insertion.commands->Close());
            if((taa_pass||fsr_pass)&&!jitter_banks.empty())m_pending_jitter_patch=std::make_unique<d3d12::temporal::jitter_upload_patch>(
                m_device.Get(),jitter_banks,m_scene_submission_epoch,m_submission_epoch,m_pending_taa_jitter.current_clip);
            auto& storage=get_current_resource_storage();
            storage.temporary_passes.insert(storage.temporary_passes.end(),owners.begin(),owners.end());
            for(const auto& allocation:allocations)storage.recorded_objects.hold(allocation.first.Get(),allocation.second);
            m_pending_taa=std::move(taa_pass);m_pending_fsr=std::move(fsr_pass);
            m_current_temporal_motion=std::move(motion_snapshot);
            m_current_temporal_depth=std::move(depth);m_temporal_insertion=std::move(insertion);
            };
            try{build(use_fsr);}
            catch(const std::exception& error)
            {
                if(!use_fsr)throw;
                m_fsr_context->invalidate();m_pending_jitter_patch.reset();
                rsx_log.warning("D3D12 FidelityFX insertion discarded; rebuilding TAA: %s",error.what());
                build(false);
            }
        }
        catch(const std::exception& error)
        {m_temporal_depth_failed=true;rsx_log.warning("D3D12 temporal insertion failed: %s",error.what());}
    }
    m_current_motion_targets.reset();
    if (ready && !discontinuity && !m_motion_target_failed)
    {
        auto scene = m_scene_capture.resource(selected.surface.id);
        if (scene && scene->GetDesc().SampleDesc.Count == 1 && scene->GetDesc().MipLevels == 1 &&
            (!m_object_motion_enabled || !m_incomplete_motion_targets.contains(scene.Get())))
        {
            auto& storage = get_current_resource_storage();
            auto* commands = storage.command_list.Get();
            try
            {
                std::shared_ptr<d3d12::temporal::motion_targets> targets;
                if (m_object_motion_enabled)
                {
                    const auto found=m_frame_motion_targets.find(scene.Get());
                    if(found!=m_frame_motion_targets.end())targets=found->second;
                }
                else
                {
                    targets=d3d12::temporal::create_motion_targets(m_device.Get(),scene.Get());
                    storage.temporary_passes.push_back(targets);
                    targets->begin(commands);
                }
                if(targets)
                {
                    std::vector<u32> validity(matches.size()+1,0);
                    for(size_t i=0;i<matches.size();++i)
                        if(matches[i].previous && i+1<m_motion_emitted.size() && m_motion_emitted[i+1])validity[i+1]=1;
                    d3d12::set_sample_positions(m_device.Get(),commands,d3d12::sample_pattern::center);
                    d3d12::temporal::resolve_motion_targets(m_device.Get(),commands,*targets,camera,m_motion_gpu_pipelines,validity);
                    m_current_motion_targets=std::move(targets);
                }
            }
            catch (const std::exception& error)
            { m_motion_target_failed = true; rsx_log.warning("D3D12 motion target diagnostics failed: %s",error.what()); }
            d3d12::set_sample_positions(m_device.Get(),commands,m_active_sample_pattern);
        }
    }
    if(m_taa_enabled&&!m_pending_taa&&!m_pending_fsr)
    {m_pending_jitter_patch.reset();m_taa_history.forget();m_taa_scene_owner.Reset();m_previous_jitter={};m_jitter_sequence.reset();m_last_temporal_backend=0;m_fsr_scene_owner.Reset();m_last_fsr_context.reset();}
    m_jitter_draws.clear();m_jitter_banks.clear();m_pending_jitter_bank={};m_jitter_overflow=false;
    m_frame_motion_targets.clear();m_incomplete_motion_targets.clear();m_frame_motion_bytes=0;m_motion_emitted.assign(1,0);
    m_motion_history.finish(ready,discontinuity,motion_prefix);
    m_scene_start_time = 0;
    m_pending_motion_constants.reset();
    m_scene_capture.reset();
}

bool D3D12GSRender::present_frame(const rsx::display_flip_info_t& info)
{
    // The UWP host redraws its own menu over the last delivered frame. Native
    // overlay refreshes may interrupt guest command recording, including inside
    // a render pass. They must never close/submit or rotate guest command storage.
    if (!info.emu_flip)
    {
        ++d3d12::runtime::native_ui_refreshes;
        if (m_frame) d3d12::ui::refresh(*m_native_ui, *m_ctx->rsxthr, *m_frame);
        return false;
    }

    if (Emu.IsPaused())
    {
        ++d3d12::runtime::paused_present_skips;
        if (m_frame) d3d12::ui::refresh(*m_native_ui, *m_ctx->rsxthr, *m_frame);
        return false; // Retain guest commands until resume; host keeps the completed image.
    }
    const auto skip_host_frame = [&]
    {
        if (m_scene_start_time > 0 || get_current_resource_storage().segments.pending())
            m_temporal_prefix_tainted = true;
        finish_scene_capture(nullptr, 0, 0);
        return false;
    };
    if (info.skip_frame)
        return skip_host_frame();
    flush_deferred_blits();
    // UI refreshes do not modify guest surfaces or advance their lifetime.
    m_ctx->rsxthr->display_ctrl().evaluate_cpu_usage_reduction_limits();
    m_feedback_snapshots.invalidate_all(); m_depth_aliases.invalidate_all(); m_half_aliases.invalidate_all(); m_volume_aliases.clear();
    ensure(info.buffer < std::size(m_ctx->display_buffers));
    const auto& display = m_ctx->display_buffers[info.buffer];
    const u32 address = rsx::get_address(m_ctx, display.offset, CELL_GCM_LOCATION_LOCAL);

    // Frame-boundary maintenance as the ps3recomp backend does at present:
    // start the PSO prebuild on the first flip, then quiet-settle background
    // library saves; and notice a device loss early with a DRED report.
    if (m_device)
    {
        d3d12::pso::tick();
        d3d12::diagnostics::check_device(m_device.Get(), "flip");
        if (check_device_status() == rsx::device_status::lost)
            return false;
    }

    // Do not let scanout choose a native view or stage guest RAM while
    // an exceptional tiled writeback still owns the pixels. LOCAL flip
    // addresses remain ordinary display offsets; the tiled publisher
    // uses the original provenance, including surviving LOCAL pages.
    if (has_tiled_attachment() && !flush_and_retire_tiled_attachment())
        return skip_host_frame();

    static const bool guarded_local_scanout = []
    {
        const auto* value = std::getenv("RSX_D3D12_GUARDED_LOCAL_SCANOUT");
        return value && value[0] == '1' && !value[1];
    }();
    if (guarded_local_scanout)
        apply_surface_invalidations();

    ID3D12Resource* source = surface_cache().get_texture_from_render_target_if_applicable(address);
    if (guarded_local_scanout && source)
    {
        const u64 key = (1ull << 63) | reinterpret_cast<u64>(source);
        const auto found = m_watched_surfaces.find(key);
        if (found == m_watched_surfaces.end())
            return skip_host_frame();
        const auto& watch = found->second;
        const auto guest = d3d12::guest_size(source);
        const auto rows = watched_grid(watch);
        const u64 bytes = u64(rows.pitch) * rows.rows;
        const u64 display_bytes = u64(display.pitch) * display.height;
        // Presentation samples the full native view, not just the
        // nominal display rectangle. Never fall back to linear RAM
        // when that view can contain pending bytes under a new layout.
        if (watch.address != address || watch.owner != m_ctx || watch.tiled || watch.is_depth ||
            display.pitch != watch.pitch || guest.width != display.width || guest.height != display.height ||
            !rows.valid() || !bytes || !display_bytes ||
            std::max(bytes, display_bytes) > UINT32_MAX ||
            std::max(bytes, display_bytes) > (1ull << 32) - address)
            return skip_host_frame();
        const auto range = utils::address_range32::start_length(address,
            static_cast<u32>(std::max(bytes, display_bytes)));
        bool linear = false;
        {
            const auto mapping = m_ctx->rsxthr->read_tile_mapping();
            linear = mapping.matches_unowned_linear_local_range(display.offset, range);
        }
        // The same alias-ordering check used for native texture
        // reads rejects a stale view or another pending producer.
        if (!linear || native_texture_read_conflicts(key, address, rows))
            return skip_host_frame();
    }
    const bool stale_display = source && native_view_is_stale(source);
    if (stale_display)
        source = nullptr;
    if(source&&menu_probe::enabled())
    {const auto d=source->GetDesc();const auto g=d3d12::guest_size(source);
     menu_probe::emit("internal_resolution",fmt::format("{\"guest_width\":%u,\"guest_height\":%u,\"host_width\":%u,\"host_height\":%u}",g.width,g.height,UINT(d.Width),d.Height));}

	if (g_cfg.video.debug_output)
	{
		static u32 traced = 0;
		if (traced++ < 8) rsx_log.warning("D3D12 flip trace: address=%x resource=%p size=%ux%u", address, source, u32(display.width), u32(display.height));
		ComPtr<ID3D12InfoQueue> messages;
		if (SUCCEEDED(m_device.As(&messages)))
		{
			for (UINT64 i = 0, count = std::min<UINT64>(messages->GetNumStoredMessages(), 64); i < count; ++i)
			{
				SIZE_T size = 0; messages->GetMessage(i, nullptr, &size);
				std::vector<std::byte> bytes(size);
				auto* message = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
				if (SUCCEEDED(messages->GetMessage(i, message, &size))) rsx_log.warning("D3D12 validation [%u]: %s", u32(message->ID), message->pDescription);
			}
			messages->ClearStoredMessages();
		}
	}
    // The standard RSX tiling setting also selects the pinned RAM
    // capture for a non-linear LOCAL display buffer. Ordinary linear
    // flips and the existing native-source path are left alone.
    bool guarded_ram_scanout = guarded_local_scanout;
    if (!source && !guarded_ram_scanout && g_cfg.video.handle_tiled_memory && display.width && display.height)
    {
        const rsx::surface_row_span rows{display.pitch, u32(display.width) * 4, display.height};
        const u64 bytes = rows.occupied_bytes();
        if (!rows.valid() || !bytes || bytes > UINT32_MAX || u64(address) + bytes > (1ull << 32))
            return skip_host_frame();
        const auto range = utils::address_range32::start_length(address, static_cast<u32>(bytes));
        const auto mapping = m_ctx->rsxthr->read_tile_mapping();
        guarded_ram_scanout = !mapping.matches_linear_local_range(display.offset, range);
    }

    // Guarded RAM capture admits only unowned pages. Do not run
    // legacy lazy writeback just to reject the watched range below:
    // a layout change may make its former linear destination invalid.
    if (!guarded_ram_scanout && !source && display.pitch && display.height)
    {
        const auto length = ::narrow<u32>(u64(display.pitch) * display.height);
        if (stale_display)
        {
            // Presentation can upload from coherent guest memory,
            // even when keeping a flagged native view bound for RSX.
            synchronize_surface_memory(address, length, false);
        }
        else if (m_has_detached_dirty_surfaces)
            synchronize_surface_reads(address, length);
    }
    static const bool adjacent_local_scanout = []
    {
        const auto* value = std::getenv("RSX_D3D12_GUARDED_LOCAL_SCANOUT_ADJACENT");
        return value && value[0] == '1' && !value[1];
    }();
    std::vector<std::byte> scanout_snapshot;
    const auto capture_local_scanout = [&]
    {
        // Finish the guest-memory capture before allocating or running
        // any GPU work. LOCAL display scanout addresses are not MAIN IO.
        const auto& fw = *m_ctx->rsxthr;
        const rsx::surface_row_span rows{display.pitch, u32(display.width) * 4, display.height};
        const auto span = rows.occupied_bytes();
        if (!fw.is_current_thread() || !rows.valid() || display.width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
            display.height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
            span > 64ull * 1024 * 1024 || address < rsx::constants::local_mem_base ||
            u64(address) + span > u64(rsx::constants::local_mem_base) + fw.local_mem_size ||
            address % 4 || rows.pitch % 4 || !m_cpu_access_queue.can_read_protected_guest_baseline() ||
            !m_guest_pages.surface_hits(address, static_cast<u32>(span)).empty())
            return false;

        scanout_snapshot.resize(rows.packed_bytes());
        return d3d12::snapshot_unowned_local_rows(fw, display.offset, address, rows,
            d3d12::local_snapshot_extent::active_rows, true, adjacent_local_scanout, scanout_snapshot);
    };
    if (guarded_ram_scanout && !source && display.width && display.height && !capture_local_scanout())
        return skip_host_frame();

    dump_diagnostic_targets();
    finish_scene_capture(source,static_cast<u32>(display.width),static_cast<u32>(display.height));
    auto& storage = get_current_resource_storage();
    auto* commands = storage.command_list.Get();
    bool bound = false;
    for (const auto& target : surface_cache().m_bound_render_targets)
        bound |= target.second && target.second == source;
    bool ram_source = false;
    if (!source && display.width && display.height)
    {
        const usz row_bytes = static_cast<usz>(display.width) * 4;
        ensure(display.pitch >= row_bytes);
        if (scanout_snapshot.empty())
            ensure(vm::check_addr(address, vm::page_readable,
                ::narrow<u32>(static_cast<usz>(display.pitch) * display.height)));
        const usz pitch = utils::align(row_bytes, 256u);
        const usz bytes = pitch * display.height;
        const usz offset = m_buffer_data.alloc<512>(bytes);
        auto* mapped = m_buffer_data.map<std::byte>(offset);
        const auto* pixels = scanout_snapshot.empty()
            ? static_cast<const std::byte*>(vm::base(address)) : scanout_snapshot.data();
        const usz input_pitch = scanout_snapshot.empty() ? usz(display.pitch) : row_bytes;
        for (u32 row = 0; row < display.height; ++row)
            std::memcpy(mapped + row * pitch, pixels + row * input_pitch, row_bytes);
        m_buffer_data.unmap(CD3DX12_RANGE(offset, offset + bytes));
        CHECK_HRESULT(m_device->CreateCommittedResource(
            d3d12::address_of(CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT)), D3D12_HEAP_FLAG_NONE,
            d3d12::address_of(CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R8G8B8A8_UNORM, display.width, display.height)),
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(storage.ram_framebuffer.GetAddressOf())));
        const D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{offset, {DXGI_FORMAT_R8G8B8A8_UNORM, display.width, display.height, 1, ::narrow<UINT>(pitch)}};
        commands->CopyTextureRegion(d3d12::address_of(CD3DX12_TEXTURE_COPY_LOCATION(storage.ram_framebuffer.Get(), 0)),
            0, 0, 0, d3d12::address_of(CD3DX12_TEXTURE_COPY_LOCATION(m_buffer_data.get_heap(), footprint)), nullptr);
        d3d12::barriers::record(commands,1, d3d12::address_of(CD3DX12_RESOURCE_BARRIER::Transition(storage.ram_framebuffer.Get(),
            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_GENERIC_READ)));
        source = storage.ram_framebuffer.Get();
        ram_source = true;
    }
    if (!source) { return false; }
    storage.recorded_objects.hold(m_device.Get(), source);
    storage.begin_present_timestamp(m_command_queue.Get());
    auto* original_source = source;
    if (bound)
        d3d12::barriers::record(commands,1, d3d12::address_of(CD3DX12_RESOURCE_BARRIER::Transition(source,
            D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_GENERIC_READ)));
    ComPtr<ID3D12Resource> output;
    if (source->GetDesc().SampleDesc.Count > 1)
    {
        auto resolved = d3d12::resolve_color(m_device.Get(), commands, source, D3D12_RESOURCE_STATE_GENERIC_READ);
        source = resolved.Get();
        storage.dirty_textures.push_back(std::move(resolved));
    }
    const auto postprocess = d3d12::presentation().postprocess();
    const UINT canvas_width = d3d12::display_extent(postprocess.width, m_frame ? static_cast<UINT>(std::max(0,m_frame->client_width())) : 0, static_cast<UINT>(display.width));
    const UINT canvas_height = d3d12::display_extent(postprocess.height, m_frame ? static_cast<UINT>(std::max(0,m_frame->client_height())) : 0, static_cast<UINT>(display.height));
    UINT width=canvas_width,height=canvas_height;
    if(!g_cfg.video.stretch_to_display_area&&display.width&&display.height&&postprocess.color_space==d3d12::output_color_space::srgb)
    {
        if(u64(width)*display.height>u64(height)*display.width)width=std::max(1u,UINT(u64(height)*display.width/display.height));
        else height=std::max(1u,UINT(u64(width)*display.height/display.width));
    }
    const auto output_mode=g_cfg.video.output_scaling.get();
    const bool fsr1=output_mode==output_scaling_mode::fsr&&width>=source->GetDesc().Width&&height>=source->GetDesc().Height;
    bool applied_fsr1=false;
    ensure(width && height);
    if (postprocess.color_space != d3d12::output_color_space::srgb && postprocess.transfer == d3d12::source_transfer::linear)
    {
        auto pass = d3d12::run_hdr_pass(m_device.Get(), commands, source, D3D12_RESOURCE_STATE_GENERIC_READ,
            width, height, postprocess, m_hdr_pipelines, d3d12::display_component_mapping(ram_source));
        output = pass->image;storage.temporary_passes.push_back(std::move(pass));
    }
    else
    {
        if (postprocess.high_quality_scale)
        {
            auto* input = source;
            auto input_state = D3D12_RESOURCE_STATE_GENERIC_READ;
            UINT mapping = d3d12::display_component_mapping(ram_source);
            for (;;)
            {
                const auto desc = input->GetDesc();
                const UINT next_width = desc.Width > UINT64(width) * 8 ? UINT((desc.Width + 7) / 8) : width;
                const UINT next_height = desc.Height > height * 8 ? (desc.Height + 7) / 8 : height;
                auto pass = d3d12::run_spatial_pass(m_device.Get(), commands, input, input_state,
                    next_width, next_height, d3d12::spatial_pass::scale, m_spatial_pipelines, mapping);
                output = pass->image;
                storage.temporary_passes.push_back(std::move(pass));
                if (next_width == width && next_height == height) break;
                input = output.Get();input_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                mapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            }
        }
        else if(fsr1)
        {
            applied_fsr1=true;
            auto pass=d3d12::run_spatial_pass(m_device.Get(),commands,source,D3D12_RESOURCE_STATE_GENERIC_READ,
                width,height,d3d12::spatial_pass::fsr1,m_spatial_pipelines,d3d12::display_component_mapping(ram_source));
            output=pass->image;storage.temporary_passes.push_back(std::move(pass));
            auto sharpen=d3d12::run_spatial_pass(m_device.Get(),commands,output.Get(),D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                width,height,d3d12::spatial_pass::rcas,m_spatial_pipelines,D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
                g_cfg.video.rcas_sharpening_intensity.get()/100.f);
            output=sharpen->image;storage.temporary_passes.push_back(std::move(sharpen));
        }
        else
        {
            CHECK_HRESULT(m_device->CreateCommittedResource(
                d3d12::address_of(CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT)), D3D12_HEAP_FLAG_NONE,
                d3d12::address_of(CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R8G8B8A8_UNORM, width, height, 1, 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)),
                D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(output.GetAddressOf())));
            if (!m_backbuffer_descriptor_heap[m_frame_index])
            {
                const D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
                CHECK_HRESULT(m_device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(m_backbuffer_descriptor_heap[m_frame_index].GetAddressOf())));
            }
            const auto rtv = m_backbuffer_descriptor_heap[m_frame_index]->GetCPUDescriptorHandleForHeapStart();
            m_device->CreateRenderTargetView(output.Get(), nullptr, rtv);
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
            srv.Format = source->GetDesc().Format;
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            srv.Texture2D.MipLevels = 1;
            srv.Shader4ComponentMapping = d3d12::display_component_mapping(ram_source);
            m_device->CreateShaderResourceView(source, &srv,
                CD3DX12_CPU_DESCRIPTOR_HANDLE(m_output_scaling_pass.texture_descriptor_heap->GetCPUDescriptorHandleForHeapStart()).Offset(m_frame_index, m_descriptor_stride_srv_cbv_uav));
            D3D12_SAMPLER_DESC sampler{};
            sampler.Filter = output_mode==output_scaling_mode::nearest?D3D12_FILTER_MIN_MAG_MIP_POINT:D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
            sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            sampler.MaxLOD = D3D12_FLOAT32_MAX;
            sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
            m_device->CreateSampler(&sampler,
                CD3DX12_CPU_DESCRIPTOR_HANDLE(m_output_scaling_pass.sampler_descriptor_heap->GetCPUDescriptorHandleForHeapStart()).Offset(m_frame_index, m_descriptor_stride_samplers));
            ID3D12DescriptorHeap* heaps[]{m_output_scaling_pass.texture_descriptor_heap, m_output_scaling_pass.sampler_descriptor_heap};
            commands->SetDescriptorHeaps(2, heaps);
            commands->SetGraphicsRootSignature(m_output_scaling_pass.root_signature);
            commands->SetPipelineState(m_output_scaling_pass.pso);
            commands->SetGraphicsRootDescriptorTable(0,
                CD3DX12_GPU_DESCRIPTOR_HANDLE(heaps[0]->GetGPUDescriptorHandleForHeapStart()).Offset(m_frame_index, m_descriptor_stride_srv_cbv_uav));
            commands->SetGraphicsRootDescriptorTable(1,
                CD3DX12_GPU_DESCRIPTOR_HANDLE(heaps[1]->GetGPUDescriptorHandleForHeapStart()).Offset(m_frame_index, m_descriptor_stride_samplers));
            const D3D12_VIEWPORT viewport{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1};
            const D3D12_RECT scissor{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
            commands->RSSetViewports(1, &viewport);
            commands->RSSetScissorRects(1, &scissor);
            commands->OMSetRenderTargets(1, &rtv, TRUE, nullptr);
            const D3D12_VERTEX_BUFFER_VIEW vertices{m_output_scaling_pass.vertex_buffer->GetGPUVirtualAddress(), 16 * sizeof(float), 4 * sizeof(float)};
            commands->IASetVertexBuffers(0, 1, &vertices);
            commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
            commands->DrawInstanced(4, 1, 0, 0);
            d3d12::barriers::record(commands,1, d3d12::address_of(CD3DX12_RESOURCE_BARRIER::Transition(output.Get(),
                D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)));
        }
        if (postprocess.fxaa)
        {
            auto pass = d3d12::run_spatial_pass(m_device.Get(), commands, output.Get(),
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, width, height,
                d3d12::spatial_pass::fxaa, m_spatial_pipelines);
            output = pass->image;storage.temporary_passes.push_back(std::move(pass));
        }
        if (postprocess.smaa)
        {
            auto pass = d3d12::run_smaa(m_device.Get(), commands, output.Get(),
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, m_smaa_pipelines);
            output = pass->image;storage.temporary_passes.push_back(std::move(pass));
        }
        if (postprocess.sharpening > 0.f)
        {
            auto pass = d3d12::run_spatial_pass(m_device.Get(), commands, output.Get(),
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, width, height,
                d3d12::spatial_pass::sharpen, m_spatial_pipelines,
                D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, postprocess.sharpening);
            output = pass->image;storage.temporary_passes.push_back(std::move(pass));
        }
        if (postprocess.color_space != d3d12::output_color_space::srgb)
        {
            auto pass = d3d12::run_hdr_pass(m_device.Get(), commands, output.Get(),
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, width, height, postprocess, m_hdr_pipelines);
            output = pass->image;storage.temporary_passes.push_back(std::move(pass));
        }
    }
    if(width!=canvas_width||height!=canvas_height)
    {
        auto pass=d3d12::run_spatial_pass(m_device.Get(),commands,output.Get(),D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
            canvas_width,canvas_height,d3d12::spatial_pass::letterbox,m_spatial_pipelines);
        output=pass->image;storage.temporary_passes.push_back(std::move(pass));
    }
    if(menu_probe::enabled())menu_probe::emit("gpu_presentation",fmt::format("{\"mode\":%u,\"fsr1_easu_rcas\":%s,\"sharpness\":%f,\"content_width\":%u,\"content_height\":%u,\"canvas_width\":%u,\"canvas_height\":%u}",u32(output_mode),applied_fsr1?"true":"false",applied_fsr1?g_cfg.video.rcas_sharpening_intensity.get()/100.f:0.f,width,height,canvas_width,canvas_height));
    if (bound)
        d3d12::barriers::record(commands,1, d3d12::address_of(CD3DX12_RESOURCE_BARRIER::Transition(original_source,
            D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_STATE_RENDER_TARGET)));
    d3d12::runtime::command_frame=m_frame_index;
    d3d12::runtime::command_descriptors=storage.descriptors_heap_index;
    d3d12::runtime::command_samplers=storage.current_sampler_index;
    d3d12::runtime::command_segments=static_cast<unsigned>(storage.segments.pending());
    d3d12::runtime::attempted_width=canvas_width;d3d12::runtime::attempted_height=canvas_height;
    storage.end_present_timestamp();
    storage.close("guest_present");
    {d3d12::runtime::operation submitting(d3d12::runtime::stage::submit);storage.execute(m_command_queue.Get(),m_temporal_insertion?&*m_temporal_insertion:nullptr);}
    // Script-only same-frame comparison. Copy after submitting the producer so
    // source and display output represent the identical guest frame.
    if (const char* root=std::getenv("RPCS3_XBOX_TEST_ROOT"))
    {
        const std::string request=std::string(root)+"/dump_presentation";
        if (fs::is_file(request))
        {
            fs::remove_file(request);
            const std::string folder=std::string(root)+fmt::format("/presentation-%llu/",GetTickCount64());
            fs::create_path(folder);
            fs::file metadata(folder+"surfaces.csv",fs::rewrite);
            metadata.write(std::string("id,address,depth,bound,source_format,plane_format,width,height,row_bytes,samples,file\n"));
            u32 id=0;
            for (auto* image:{source,output.Get()})
            {
                ComPtr<ID3D12CommandAllocator> allocator;
                ComPtr<ID3D12GraphicsCommandList> copy;
                CHECK_HRESULT(m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&allocator)));
                CHECK_HRESULT(m_device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,allocator.Get(),nullptr,IID_PPV_ARGS(&copy)));
                const auto state=id==1?D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE:
                    image==original_source&&bound?D3D12_RESOURCE_STATE_RENDER_TARGET:D3D12_RESOURCE_STATE_GENERIC_READ;
                const auto plane=d3d12::download_plane(m_device.Get(),m_command_queue.Get(),copy.Get(),image,state,0);
                const auto file=fmt::format("surface-%u.bin",id);
                fs::file data(folder+file,fs::rewrite);data.write(plane.bytes.data(),plane.bytes.size());
                metadata.write(fmt::format("%u,0,0,0,%u,%u,%u,%u,%llu,1,%s\n",id++,u32(image->GetDesc().Format),u32(plane.format),plane.width,plane.height,u64(plane.row_bytes),file));
            }
            rsx_log.notice("D3D12 same-frame presentation comparison: %s",folder);
        }
    }

    m_temporal_insertion.reset();
    if(m_pending_jitter_patch){m_pending_jitter_patch->submitted();m_pending_jitter_patch.reset();}
    if(m_pending_taa)
    {
        m_last_temporal_backend=1;m_fsr_scene_owner.Reset();m_last_fsr_context.reset();
        m_taa_history.commit(m_device.Get(),*m_pending_taa->frame,m_pending_taa_identity);
        m_taa_scene_owner=m_pending_taa->scene;
        m_previous_jitter=m_pending_taa_jitter.current_clip;
        m_pending_taa.reset();
    }
    if(m_pending_fsr)
    {
        m_last_temporal_backend=2;m_last_fsr_context=m_pending_fsr->dispatch->context;m_last_fsr_sequence=m_taa_sequence;m_taa_history.forget();m_taa_scene_owner.Reset();
        m_fsr_scene_owner=m_pending_fsr->dispatch->inputs->scene;m_previous_jitter=m_pending_taa_jitter.current_clip;
        m_pending_fsr.reset();
    }
    m_temporal_prefix_tainted=false;
    storage.dirty_textures.push_back(output); // retain through producer GPU completion
    d3d12::runtime::published(display.width,display.height,canvas_width,canvas_height);
    collect_retired_surfaces(storage);
    CHECK_HRESULT(m_command_queue->Signal(storage.frame_finished_fence.Get(), storage.fence_value));
    CHECK_HRESULT(storage.frame_finished_fence->SetEventOnCompletion(storage.fence_value++, storage.frame_finished_handle));
    if (rsx::frame_profile::settings().collection != rsx::frame_profile::mode::off)
    {
        rsx::frame_profile::sample(rsx::frame_profile::gauge::d3d12_guest_texture_cache_bytes, texture_cache_owned_bytes());
        rsx::frame_profile::sample(rsx::frame_profile::gauge::d3d12_current_slot_refs_bytes, storage.recorded_objects.bytes());
    }
    storage.in_use = true;
    storage.buffer_heap_get_pos = m_buffer_data.get_current_put_pos_minus_one();
    storage.readback_heap_get_pos = m_readback_resources.get_current_put_pos_minus_one();
    m_frame_index ^= 1;
    auto& next = get_current_resource_storage();
    const bool reclaim = next.in_use;
    next.wait_and_clean();
    if (reclaim)
    {
        m_buffer_data.set_get_pos(next.buffer_heap_get_pos);
        m_readback_resources.set_get_pos(next.readback_heap_get_pos);
    }
    m_buffer_data.begin_batch();
    static u32 profile_frames = 0;
    if (++profile_frames % 120 == 0)
        rsx_log.notice("D3D12 CPU profile us: draws=%llu count=%llu program=%llu vertex_texture=%llu constants=%llu descriptors=%llu targets=%llu",
            m_timers.draw_calls_duration, m_timers.draw_calls_count, m_timers.program_load_duration,
            m_timers.vertex_index_duration, m_timers.constants_duration, m_timers.texture_duration, m_timers.prepare_rtt_duration);
    if (profile_frames % 120 == 0)
    {
        const auto queries=m_query_pool.stats();
        rsx_log.notice("D3D12 amortized work: clear_loads_avoided=%llu query_resolves=%llu query_maps=%llu query_retirement_visits=%llu query_auxiliary_submissions=%llu readback_planes=%llu readback_submissions=%llu transfer_allocations=%llu transfer_reuses=%llu msaa_allocations=%llu msaa_reuses=%llu pso_state_reuses=%llu pso_state_lookups=%llu texture_bank_copies=%llu texture_bank_reuses=%llu",
            m_clear_loads_avoided,queries.resolve_calls,queries.result_maps,queries.retirement_visits,queries.auxiliary_submissions,d3d12::readback_planes,d3d12::readback_submissions,d3d12::readback_workspace_allocations,d3d12::readback_workspace_reuses,m_sample_pipeline_cache.expanded_allocations,m_sample_pipeline_cache.expanded_reuses,d3d12::pipeline_state_reuses,d3d12::pipeline_state_lookups,d3d12::texture_bank_copies,d3d12::texture_bank_reuses);
    }
    if (profile_frames % 120 == 0)
        rsx_log.notice("D3D12 upload profile: vertex_us=%llu texture_us=%llu vertex_bytes=%llu texture_bytes=%llu",
            m_timers.vertex_upload_duration, m_timers.texture_upload_duration, m_timers.buffer_upload_size, m_timers.texture_upload_bytes);
    if(g_cfg.video.debug_overlay||g_cfg.io.pad_debug_overlay)
    {
        std::string text;
        if(g_cfg.video.debug_overlay)text=fmt::format("D3D12 native | Guest %ux%u | Output %ux%u\nDraw calls: %u | PSO hits: %llu | PSO misses: %llu\n",u32(display.width),u32(display.height),canvas_width,canvas_height,m_timers.draw_calls_count,d3d12::runtime::pso_hits.load(),d3d12::runtime::pso_misses.load());
        if(g_cfg.io.pad_debug_overlay)
        {
            std::lock_guard lock(pad::g_pad_mutex);
            if(auto* thread=pad::get_pad_thread(true))
            {
                const auto& controller=thread->GetPads()[0];
                if(controller)
                {
                    u32 buttons=0;for(const auto& button:controller->m_buttons)if(button.m_pressed)buttons|=button.m_outKeyCode;
                    fmt::append(text,"Pad 1: status=%x buttons=%x sticks=%u,%u,%u,%u\n",controller->m_port_status,buttons,controller->m_sticks[0].m_value,controller->m_sticks[1].m_value,controller->m_sticks[2].m_value,controller->m_sticks[3].m_value);
                    if(menu_probe::enabled())menu_probe::emit("input_state",fmt::format("{\"status\":%u,\"buttons\":%u,\"axis0\":%u,\"axis1\":%u,\"axis2\":%u,\"axis3\":%u}",controller->m_port_status,buttons,controller->m_sticks[0].m_value,controller->m_sticks[1].m_value,controller->m_sticks[2].m_value,controller->m_sticks[3].m_value));
                }
            }
        }
        rsx::overlays::set_debug_overlay_text(std::move(text));
    }
    reset_timer();
    auto overlay=d3d12::ui::capture(*m_native_ui,*m_ctx->rsxthr,UINT(output->GetDesc().Width),output->GetDesc().Height);
    d3d12::presentation().publish(output.Get(),postprocess.color_space,postprocess.white_nits,overlay);
    const auto profile_readback_start = steady_clock::now();
    const bool gpu_host=d3d12::presentation().gpu_consumer();
    const bool screenshot=g_user_asked_for_screenshot.exchange(false);
    if (m_frame && m_frame->can_consume_frame() && (!gpu_host||screenshot))
    {
        if(screenshot)++d3d12::runtime::screenshot_readbacks;else ++d3d12::runtime::cpu_frame_readbacks;
        d3d12::enqueue_uwp_frame(m_device.Get(), m_command_queue.Get(), output.Get(), [host=m_frame, ui=m_native_ui, snapshot=std::move(overlay),screenshot,gpu_host](d3d12::cpu_frame&& frame)
        {
            if (host->can_consume_frame())
            {
                if (screenshot)
                    host->take_screenshot(std::vector<u8>(frame.pixels),frame.width,frame.height,true);
                if(!gpu_host)d3d12::ui::deliver(*ui, snapshot, std::move(frame), *host);
            }
        });
    }
    if (profile_frames % 120 == 0) rsx_log.notice("D3D12 readback CPU us: %lld", std::chrono::duration_cast<std::chrono::microseconds>(steady_clock::now()-profile_readback_start).count());
    d3d12::profile::frame();
    return true;
}

bool D3D12GSRender::on_access_violation(rsx::context*, u32 address, bool is_writing)
{
	// Match Vulkan/OpenGL: finish pending RSX memory-manager writes before
	// deciding which cache/report controller owns this fault.
	rsx::mm_flush(address);
	if (!m_guest_pages.surface_hits(address, 1).empty())
	{
		request_surface_memory(address & ~4095u, 4096, is_writing);
		if (is_writing) invalidate_address(address);
		return true;
	}
	if (!is_writing)
	{
		return false;
	}

	if (invalidate_address(address))
	{
		{
			std::lock_guard lock(m_surface_invalidation_mutex);
			m_surface_invalidations.emplace_back(address & ~4095u, 4096);
		}
		rsx_log.warning("Reporting Cell writing to 0x%x", address);
		return true;
	}

	return false;
}

void D3D12GSRender::apply_surface_invalidations()
{
	std::vector<std::pair<u32, u32>> ranges;
	std::vector<utils::address_range32> tile_ranges;
	{
		std::lock_guard lock(m_surface_invalidation_mutex);
		ranges.swap(m_surface_invalidations);
		tile_ranges.swap(m_tile_texture_invalidations);
	}
	// These are layout changes, not guest writes. Do not retire an
	// owner with pending GPU bytes or unbind a live attachment here.
	const auto io_changes = m_ctx->rsxthr->take_tile_io_invalidations();
	if (io_changes && io_changes->all)
	{
		// Invalidate disjoint halves; a 4 GiB length won't fit in u32.
		invalidate_context_textures(0, 0x80000000u);
		invalidate_context_textures(0x80000000u, 0x80000000u);
		tile_ranges.push_back(utils::address_range32::start_length(0, rsx::constants::local_mem_base));
		constexpr u32 local_base = rsx::constants::local_mem_base;
		const u64 local_bytes = m_ctx->rsxthr->local_mem_size;
		if (guard_linear_local_framebuffers() && local_bytes && local_bytes <= (1ull << 32) - local_base)
			tile_ranges.push_back(utils::address_range32::start_length(local_base, static_cast<u32>(local_bytes)));
	}
	else
	{
		if (io_changes)
			tile_ranges.insert(tile_ranges.end(), io_changes->ranges.begin(), io_changes->ranges.begin() + io_changes->count);
		for (const auto& range : tile_ranges)
			invalidate_context_textures(range.start, range.length());
	}
	if (io_changes && guard_linear_main_framebuffers())
	{
		// MAIN IO remaps can change provenance even when the currently
		// decoded framebuffer EA is unchanged. Only the firmware journal
		// feeds this path; ordinary tile notices keep their old policy.
		if (io_changes->all)
		{
			const auto full_main = utils::address_range32::start_length(0, rsx::constants::local_mem_base);
			retire_clean_tile_surface_views(std::span<const utils::address_range32>(&full_main, 1),
				surface_retirement_cause::main_io_mapping);
		}
		else
			retire_clean_tile_surface_views(std::span<const utils::address_range32>(io_changes->ranges.data(), io_changes->count),
				surface_retirement_cause::main_io_mapping);
	}
	if (!tile_ranges.empty())
		retire_clean_tile_surface_views(tile_ranges);
	const auto local_losses = m_ctx->rsxthr->take_local_vm_backing_invalidations();
	if (local_losses && guard_linear_local_framebuffers())
	{
		// Copy the firmware journal first. No GPU work or cache callback
		// runs under VM/firmware locks. This is cache retirement only.
		constexpr u32 begin = rsx::constants::local_mem_base;
		const u64 end = std::min<u64>(u64(begin) + m_ctx->rsxthr->local_mem_size, 1ull << 32);
		std::array<utils::address_range32, std::tuple_size_v<decltype(local_losses->ranges)>> clipped{};
		usz count = 0;
		const auto append = [&](u64 first, u64 limit)
		{
			first = std::max<u64>(first, begin);
			limit = std::min(limit, end);
			if (first < limit)
				clipped[count++] = utils::address_range32::start_end(static_cast<u32>(first), static_cast<u32>(limit - 1));
		};
		if (local_losses->all)
			append(begin, end);
		else
			for (usz i = 0; i < local_losses->count; ++i)
				append(local_losses->ranges[i].start, u64(local_losses->ranges[i].end) + 1);
		const auto losses = std::span<const utils::address_range32>(clipped.data(), count);
		for (const auto& loss : losses)
			invalidate_context_textures(loss.start, loss.length());
		retire_clean_tile_surface_views(losses, local_losses->all ? surface_retirement_cause::local_backing_unknown :
			surface_retirement_cause::local_backing);
	}
	const auto tiled_images = tiled_attachment_images();
	for (const auto& [address, length] : ranges)
		if (surface_cache().invalidate_memory_range(address, length, tiled_images))
		{
			m_ctx->graphics_state |= rsx::pipeline_state::rtt_config_dirty;
			m_ctx->graphics_state |= rsx::pipeline_state::vertex_program_state_dirty;
			m_ctx->graphics_state |= rsx::pipeline_state::fragment_program_state_dirty;
		}
}

bool D3D12GSRender::ordinary_surface_origin::local_backing_current(const rsx::fw_device_state& fw) const
{
	if (!range.valid() || !source.is_local_for(range.start))
		return false;
	const vm::mapped_range_pin pin(range.start, range.length(), false);
	if (!pin)
		return false;
	const auto mapping = fw.read_tile_mapping();
	return mapping.translation_revision() == translation_revision &&
		mapping.matches_unowned_linear_local_range(source.offset, range) &&
		d3d12::linear_backing_revisions_match(pin, range, backing_revisions, false, range.start, range.length());
}

void D3D12GSRender::retire_clean_tile_surface_views(std::span<const utils::address_range32> ranges,
	surface_retirement_cause cause)
{
	const bool local_backing_loss = cause == surface_retirement_cause::local_backing ||
		cause == surface_retirement_cause::local_backing_unknown;
	const bool main_io_change = cause == surface_retirement_cause::main_io_mapping;
	const bool tracked_origin = cause != surface_retirement_cause::tile_layout;
	// Fault watches are indexed by actual guest pages, including across
	// contexts. Keep a watch as long as its GPU owner may be authoritative.
	std::unordered_set<u64> affected;
	constexpr u64 local_base = rsx::constants::local_mem_base;
	const u64 local_end = std::min<u64>(local_base + m_ctx->rsxthr->local_mem_size, 1ull << 32);
	const bool guard_local = guard_linear_local_framebuffers();
	const auto add_hits = [&](u64 begin, u64 end)
	{
		if (begin >= end)
			return;
		const auto hits = m_guest_pages.surface_hits(static_cast<u32>(begin), static_cast<u32>(end - begin));
		affected.insert(hits.begin(), hits.end());
	};
	for (const auto& range : ranges)
	{
		if (!range.valid())
			continue;
		const u64 end = u64(range.end) + 1;
		if (!local_backing_loss)
			add_hits(range.start, std::min(end, local_base));
		// Local tiling stays CPU-transparent, but guarded native
		// attachments must recheck admission when the layout changes.
		if (guard_local && !main_io_change)
			add_hits(std::max<u64>(range.start, local_base), std::min(end, local_end));
	}

	for (u64 key : affected)
	{
		const auto found = m_watched_surfaces.find(key);
		if (found == m_watched_surfaces.end())
			continue;
		const auto& watch = found->second;
		if (watch.tiled)
			continue; // only the tiled retire path can give up this authority
		if (tracked_origin)
		{
			const auto& origin = watch.linear_origin;
			if (!origin || !(main_io_change ? origin->source.is_main_for(watch.address) :
				origin->source.is_local_for(watch.address)) ||
				std::none_of(ranges.begin(), ranges.end(), [&](const auto& change)
					{ return change.overlaps(origin->range); }))
				continue; // sharing a watched page is not a provenance match
		}
		const bool pending = watch.needs_writeback() || watch.shared_writeback_pending || watch.pending_blit ||
			watch.merged_color_view || watch.blit_view_stale || watch.alias_stencil_reload_pending;
		// Precise VM events can reach this safe point after a clean view
		// was already recreated on the new backing. A matching private
		// snapshot permits keeping that cache entry. This says nothing
		// about GPU write authority and never rescues a dirty owner.
		if (cause == surface_retirement_cause::local_backing && !pending &&
			watch.linear_origin->local_backing_current(*m_ctx->rsxthr))
			continue;
		auto* image = watch.resource.Get();
		{
			std::unique_lock lock(m_context_cache_mutex);
			const auto owner = m_context_caches.find(watch.owner);
			if (owner == m_context_caches.end())
				continue;
			auto& surfaces = owner->second->surfaces;
			const bool bound = surfaces.m_bound_depth_stencil.second == image ||
				std::any_of(surfaces.m_bound_render_targets.begin(), surfaces.m_bound_render_targets.end(),
					[image](const auto& target) { return target.second == image; });

			if (bound && (!tracked_origin || pending))
			{
				// Recheck the active bindings at the next target prepare,
				// not in the middle of handling this layout notification.
				owner->first->graphics_state |= rsx::pipeline_state::rtt_config_dirty |
					rsx::pipeline_state::vertex_program_state_dirty | rsx::pipeline_state::fragment_program_state_dirty;
				continue;
			}
			if (pending || !surfaces.invalidate_attachment(watch.address, image, watch.is_depth))
				continue; // do not erase another owner's protection
			if (bound)
			{
				owner->first->graphics_state |= rsx::pipeline_state::rtt_config_dirty |
					rsx::pipeline_state::vertex_program_state_dirty | rsx::pipeline_state::fragment_program_state_dirty;
				if (watch.owner == m_ctx)
				{
					m_targets_bound = false;
					m_targets_dirty = true;
				}
			}
		}

		// invalidate_attachment retains the native resource and descriptor
		// on the owning cache's existing fence-retirement path.
		m_feedback_snapshots.invalidate(image);
		m_depth_aliases.invalidate(image);
		m_half_aliases.invalidate(image);
		m_volume_aliases.invalidate(image);
		remove_watched_surface(key);
	}
}

void D3D12GSRender::write_barrier(u32 address, u32 range)
{
	ensure(m_ctx->rsxthr->is_current_thread());
	synchronize_surface_memory(address, range, true);
	{
		std::lock_guard lock(m_surface_invalidation_mutex);
		m_surface_invalidations.emplace_back(address, range);
	}
	apply_surface_invalidations();
}

rsx::flags32_t D3D12GSRender::read_barrier(u32 address, u32 range, bool unconditional)
{
	request_surface_memory(address, range, false);
	return 0;
}

std::array<ID3D12Resource*, 2> D3D12GSRender::tiled_attachment_images() const
{
	std::array<ID3D12Resource*, 2> result{};
	for (usz i = 0; i < result.size(); ++i)
		if (const auto found = m_watched_surfaces.find(m_tiled_attachment_keys[i]); found != m_watched_surfaces.end())
			result[i] = found->second.resource.Get();
	return result;
}

bool D3D12GSRender::has_pending_tiled_vm_unmap() const
{
	for (const u64 key : m_tiled_attachment_keys)
		if (const auto found = m_watched_surfaces.find(key); key && found != m_watched_surfaces.end() &&
			found->second.tiled && found->second.tiled->retire_after_vm_unmap)
			return true;
	return false;
}

bool D3D12GSRender::arm_tiled_attachment_watch(ID3D12Resource* image,
	exclusive_attachment_seed seed, std::optional<rsx::surface_color_format> color)
{
	tiled_attachment_request request{image, std::move(seed), color};
	return arm_tiled_attachment_group(std::span<tiled_attachment_request>(&request, 1));
}

bool D3D12GSRender::arm_tiled_attachment_group(std::span<tiled_attachment_request> requests)
{
	using traits = d3d12::common_surface_traits;
	if (requests.empty() || requests.size() > m_tiled_attachment_keys.size() || has_tiled_attachment() ||
		!m_ctx->rsxthr->is_current_thread() || !m_cpu_access_queue.can_read_protected_guest_baseline())
		return false;

	if (requests.size() == 2)
	{
		const auto* a = std::get_if<0>(&requests[0].seed);
		const auto* b = std::get_if<0>(&requests[1].seed);
		const auto* local = std::get_if<1>(&requests[1].seed);
		const auto* local_color = std::get_if<2>(&requests[0].seed);
		if (requests[0].image == requests[1].image)
			return false;
		if (local_color)
		{
			// Admission acquires independent firmware slots; the group
			// page claim below independently rejects page overlap.
			if (!local || !requests[0].color || requests[1].color ||
				local_color->is_main() || local->is_main() ||
				local_color->color != rsx::surface_color_format::a8r8g8b8 ||
				(local->depth != rsx::surface_depth_format2::z16_uint && local->depth != rsx::surface_depth_format2::z24s8_uint) ||
				!requests[0].image || requests[0].image->GetDesc().SampleDesc.Count != 1 ||
				local_color->plan.range.overlaps(local->plan.range) ||
				!local_color->plan.word || !local->plan.word ||
				local_color->plan.grid.row_bytes / local_color->plan.word != local->plan.grid.row_bytes / local->plan.word ||
				local_color->plan.grid.rows != local->plan.grid.rows)
				return false;
		}
		else if (!a || (!b && !local))
			return false;
		if (a && b && !traits::disjoint_tiled_attachment_plans(a->plan, b->plan))
			return false;
		if (a && local && (!requests[0].color || requests[1].color ||
			a->plan.logical_range.overlaps(local->plan.range) ||
			u64(a->plan.tile.base_address) + a->plan.tile.descriptor.size > local->plan.range.start ||
			!a->plan.word || !local->plan.word ||
			a->plan.row_bytes / a->plan.word != local->plan.grid.row_bytes / local->plan.word ||
			a->plan.rows != local->plan.grid.rows))
			return false;
	}

	std::array<u64, 2> keys{};
	std::array<std::optional<watched_surface>, 2> records;
	std::array<d3d12::guest_pages::exclusive_surface_claim, 2> claims{};
	usz claim_count = 0;
	for (auto& [image, seed, color] : requests)
	{
		const bool depth = !color;
		const usz role = depth ? 1 : 0;
		const u64 key = (1ull << 63) | reinterpret_cast<u64>(image);
		if (!image || keys[role] || m_watched_surfaces.contains(key))
			return false;
		const auto* main = std::get_if<0>(&seed);
		const auto* local_depth = std::get_if<1>(&seed);
		const auto* local_color = std::get_if<2>(&seed);
		if (local_depth)
		{
			const auto samples = image->GetDesc().SampleDesc.Count;
			if (!depth || !traits::tiled_integer_depth_word(local_depth->depth) ||
				(requests.size() == 1 && samples != 1 &&
				 ((samples != 2 && samples != 4) || local_depth->depth != rsx::surface_depth_format2::z16_uint)))
				return false;
		}
		if (local_color)
		{
			const auto samples = image->GetDesc().SampleDesc.Count;
			if (depth || *color != local_color->color ||
				(samples != 1 && ((samples != 2 && samples != 4) || *color != rsx::surface_color_format::a8r8g8b8)))
				return false;
		}
		const traits::local_linear_owner_seed* local = local_depth
			? static_cast<const traits::local_linear_owner_seed*>(local_depth) : local_color;
		const u32 address = main ? main->plan.logical_range.start : local->plan.range.start;
		auto descriptor = surface_cache().descriptor_for(address, image, depth);
		if (!descriptor || descriptor->is_depth_surface() != depth || descriptor->guest_needs_writeback())
			return false;
		const auto zeta = depth ? descriptor->get_surface_depth_format() : rsx::surface_depth_format2::z16_uint;
		const u32 word = color ? traits::tiled_color_word(*color) : traits::tiled_integer_depth_word(zeta);
		if (!word || (main ? main->plan.word != word : (local->plan.word != word || (local_depth && local_depth->depth != zeta))) ||
			(color && descriptor->get_surface_color_format() != *color))
			return false;

		const u32 pitch = main ? main->plan.tile.descriptor.pitch : local->plan.grid.pitch;
		const auto pattern = descriptor->requested_sample_pattern();
		auto& record = records[role].emplace(watched_surface{image, m_ctx, pattern,
			address, pitch, color.value_or(rsx::surface_color_format::a8r8g8b8), zeta, depth, false, std::move(descriptor)});
		record.tiled = std::make_shared<tiled_surface_watch>(tiled_surface_watch{std::move(seed)});
		keys[role] = key;
		claims[claim_count++] = {key, record.tiled->physical_pages()};
	}

	if (records[0] && records[1])
	{
		const auto color = records[0]->resource->GetDesc();
		const auto depth = records[1]->resource->GetDesc();
		if (color.SampleDesc.Count != depth.SampleDesc.Count || color.SampleDesc.Quality != depth.SampleDesc.Quality ||
			records[0]->pattern != records[1]->pattern)
			return false;
	}

	// Fault routing needs the provisional records before changing native
	// page protection. Do not publish the logical EA in the linear index.
	std::array<u64, 2> inserted{};
	const auto abort = [&]
	{
		for (const u64 key : inserted)
			if (key)
				remove_watched_surface(key);
	};
	try
	{
		for (usz role = 0; role < keys.size(); ++role)
		{
			if (!keys[role]) continue;
			const auto result = m_watched_surfaces.emplace(keys[role], std::move(*records[role]));
			ensure(result.second);
			inserted[role] = keys[role];
		}
		if (m_guest_pages.try_claim_exclusive_surfaces(
			std::span<const d3d12::guest_pages::exclusive_surface_claim>(claims).first(claim_count)))
		{
			m_tiled_attachment_keys = keys;
			UINT64 budget = 64ull * 1024 * 1024;
			auto& storage = get_current_resource_storage();
			const d3d12::common_surface_batch batch{storage, m_device.Get(), &m_sample_pipeline_cache};
			for (const u64 key : keys)
			{
				if (!key) continue;
				auto& watch = m_watched_surfaces.at(key);
				// If another restore fails, recorded uploads must still
				// own their resources until the normal fence retires them.
				storage.recorded_objects.hold(m_device.Get(), watch.resource.Get());
				if (watch.is_depth)
				{
					const auto* local = watch.tiled->local_seed();
					if (!(local ? traits::record_local_depth_restore(batch, *m_ctx->rsxthr, *watch.common,
						*local, m_guest_pages, key, budget) :
						traits::record_tiled_integer_depth_restore(batch, *m_ctx->rsxthr, *watch.common,
							*watch.tiled->main_seed(), m_guest_pages, key, budget)))
						break;
					watch.common->record_full_gpu_content();
					watch.common->record_tiled_guest_visibility();
				}
				else
				{
					const auto* local = watch.tiled->local_color_seed();
					if (!(local ? traits::record_local_color_owner_restore(batch, *m_ctx->rsxthr, *watch.common,
						*local, m_guest_pages, key, budget) : traits::restore_tiled_color_owner(batch, *m_ctx->rsxthr,
							*watch.common, *watch.tiled->main_seed(), m_guest_pages, key, budget)))
						break;
				}
				--claim_count;
			}
			if (!claim_count)
				return true;
		}
	}
	catch (...)
	{
		abort();
		throw;
	}
	// These watches are provisional and clean: no clear/draw was emitted.
	// The caller retires unsuccessful bindings using the cache's fence path.
	abort();
	return false;
}

bool D3D12GSRender::set_tiled_attachment_write_rect(D3D12_RECT& rect)
{
	ensure(has_tiled_attachment());
	for (const u64 key : m_tiled_attachment_keys)
	{
		if (!key) continue;
		const auto& watch = m_watched_surfaces.at(key);
		ensure(watch.tiled && !watch.needs_writeback() && !watch.tiled->write_rect);
		const auto* main = watch.tiled->main_seed();
		const auto* local = watch.tiled->local_linear_seed();
		const u32 samples = watch.resource->GetDesc().SampleDesc.Count;
		const u32 sx = samples > 1 ? 2 : 1;
		const u32 sy = samples > 1 ? samples / 2 : 1;
		const LONG width = static_cast<LONG>(main ? main->plan.row_bytes / (main->plan.word * sx) :
			local->plan.grid.row_bytes / (local->plan.word * sx));
		const LONG height = static_cast<LONG>((main ? main->plan.rows : local->plan.grid.rows) / sy);
		rect.left = std::clamp(rect.left, 0l, width);
		rect.right = std::clamp(rect.right, 0l, width);
		rect.top = std::clamp(rect.top, 0l, height);
		rect.bottom = std::clamp(rect.bottom, 0l, height);
	}
	if (rect.left >= rect.right || rect.top >= rect.bottom)
		return false;

	for (const u64 key : m_tiled_attachment_keys)
	{
		if (!key) continue;
		auto& watch = m_watched_surfaces.at(key);
		const u32 samples = watch.resource->GetDesc().SampleDesc.Count;
		const u32 sx = samples > 1 ? 2 : 1;
		const u32 sy = samples > 1 ? samples / 2 : 1;
		watch.tiled->write_rect = rsx::surface_grid_rect{static_cast<u32>(rect.left) * sx,
			static_cast<u32>(rect.top) * sy, static_cast<u32>(rect.right - rect.left) * sx,
			static_cast<u32>(rect.bottom - rect.top) * sy};
	}
	return true;
}

bool D3D12GSRender::flush_and_retire_tiled_attachment()
{
	if (!has_tiled_attachment())
		return true;
	if (m_tiled_flush_inhibited || !m_ctx->rsxthr->is_current_thread() || m_ctx->rsxthr->external_interrupt_lock ||
		!m_cpu_access_queue.can_read_protected_guest_baseline())
		return false;
	// Owners are physically disjoint. Stop on failure; keep the failed
	// and subsequent records authoritative without undoing committed runs.
	for (const u64 key : m_tiled_attachment_keys)
		if (key && !retire_tiled_attachment(key))
			return false;
	return true;
}

bool D3D12GSRender::retire_tiled_attachment(u64 key)
{
	ensure(is_tiled_attachment_key(key));
	const auto found = m_watched_surfaces.find(key);
	if (found == m_watched_surfaces.end() || !found->second.tiled || found->second.owner != m_ctx)
		return false;

	auto& watch = found->second;
	const auto* seed = watch.tiled->main_seed();
	const auto* local = watch.tiled->local_seed();
	const auto* local_color = watch.tiled->local_color_seed();
	ensure(watch.common && watch.common->uses_tiled_guest_storage() &&
		!watch.shared_writeback_pending && !watch.pending_blit && !watch.merged_color_view && !watch.blit_view_stale);
	auto* image = watch.resource.Get();

	if (watch.needs_writeback())
	{
		d3d12::common_surface_batch batch{get_current_resource_storage(), m_device.Get(), &m_sample_pipeline_cache};
		batch.queue = m_command_queue.Get();
		batch.readback = &m_readback_resources;
		using traits = d3d12::common_surface_traits;
		if ((local_color && !watch.tiled->write_rect) ||
			(local && (!watch.tiled->write_rect ||
				(!watch.pending_z24s8.depth && !watch.pending_z24s8.stencil_mask))))
			return false;
		const auto committed = local_color
			? traits::publish_exact_local_color(batch, *m_ctx->rsxthr, *watch.common, *local_color, m_guest_pages, key,
				watch.pending_color, *watch.tiled->write_rect, watch.tiled->retire_after_vm_unmap, watch.tiled->sample_writes)
			: local
			? traits::publish_exact_local_depth(batch, *m_ctx->rsxthr, *watch.common, *local, m_guest_pages, key,
				watch.pending_z24s8, *watch.tiled->write_rect, watch.tiled->retire_after_vm_unmap, watch.tiled->sample_writes)
			: (watch.is_depth
				? traits::publish_exact_tiled_integer_depth(batch, *m_ctx->rsxthr, *watch.common, *seed,
					m_guest_pages, key, watch.pending_z24s8, watch.tiled->write_rect, watch.tiled->sample_writes)
				: traits::publish_exact_tiled_color(batch, *m_ctx->rsxthr, *watch.common, *seed,
					m_guest_pages, key, watch.color, watch.pending_color,
					watch.tiled->write_rect, watch.tiled->sample_writes));
		if (!committed)
			return false; // retain watch, native image, lease and GPU authority
		d3d12::runtime::surface_readback_bytes += committed->readback_bytes;
		rsx::frame_profile::count(rsx::frame_profile::metric::d3d12_surface_writeback_bytes, committed->committed_bytes);
		watch.common->record_tiled_guest_visibility();
		for (const auto& range : watch.tiled->physical_pages())
			invalidate_context_textures(range.address, static_cast<u32>(range.size));
	}
	if (!invalidate_watched_attachment(watch))
		return false;
	m_feedback_snapshots.invalidate(image);
	m_depth_aliases.invalidate(image);
	m_half_aliases.invalidate(image);
	m_volume_aliases.invalidate(image);
	remove_watched_surface(key);
	m_targets_dirty = true;
	m_targets_bound = false;
	return true;
}

void D3D12GSRender::remove_watched_surface(u64 key)
{
	if (is_tiled_attachment_key(key))
	{
		const auto owner = m_watched_surfaces.find(key);
		ensure(owner != m_watched_surfaces.end() && !owner->second.needs_writeback());
		m_tiled_attachment_keys[owner->second.is_depth ? 1 : 0] = 0;
	}
	m_guest_pages.remove(key);
	if (const auto found = m_watched_surfaces.find(key); found != m_watched_surfaces.end())
	{
		const auto index = m_watched_surface_ranges.find(found->second.address);
		if (index != m_watched_surface_ranges.end() && index->second == key)
			m_watched_surface_ranges.erase(found->second.address);
		m_watched_surfaces.erase(found);
	}
}

void D3D12GSRender::retire_transient_color_views(rsx::render_targets& surfaces)
{
	for (auto& view : surfaces.m_transient_color_views)
	{
		auto* image = view.Get();
		if (!image) continue;
		const u64 key = (1ull << 63) | reinterpret_cast<u64>(image);
		if (const auto found = m_watched_surfaces.find(key); found != m_watched_surfaces.end())
			ensure(!found->second.needs_writeback() && !found->second.shared_writeback_pending);
		surfaces.invalidate_attachment(0, image, false);
		remove_watched_surface(key);
	}
}

void D3D12GSRender::on_invalidate_memory_range(rsx::context*, const utils::address_range32& range, rsx::invalidation_cause cause)
{
	// RSX calls this under its engine/task exclusion, including from the
	// unmapping CPU when the renderer has been stopped for a capture.
	if (cause != rsx::invalidation_cause::unmap)
	{
        if(range.start==0&&range.end==umax)flush_deferred_blits();
		const auto hits = m_guest_pages.surface_hits(range.start, range.length());
		if (std::any_of(hits.begin(), hits.end(), [&](u64 key) { return is_tiled_attachment_key(key); }))
			fmt::throw_exception("D3D12 tiled owner requires writeback before a VM-locked capture");
		synchronize_surface_memory(range.start, range.length(), false);
		return;
	}
	// Exclusive owners watch texel pages, not every page in the
	// VM envelope they must validate for publication. Loss in a gap
	// must schedule retirement too, including MAIN linear/permuted
	// targets. The exact FW journal still decides which bytes survived.
    if(range.start==0&&range.end==umax){m_deferred_blits.discard_unmapped(0,0x80000000u);m_deferred_blits.discard_unmapped(0x80000000u,0x80000000u);}
    else m_deferred_blits.discard_unmapped(range.start,range.length());
	for (const auto key : m_tiled_attachment_keys)
		if (key)
		{
			auto& record = m_watched_surfaces.at(key);
			if (record.tiled->vm_envelope_overlaps(range))
				record.tiled->retire_after_vm_unmap = true;
		}
	for (u64 key : m_guest_pages.surface_hits(range.start, range.length()))
	{
		if (const auto found = m_watched_surfaces.find(key); found != m_watched_surfaces.end())
		{
			if (found->second.tiled)
			{
				// Flags already say unmapped. Do not try to pin memory
				// or wait on GPU here. Native VM evidence lives in FW.
				found->second.tiled->retire_after_vm_unmap = true;
				m_guest_pages.forget_exclusive_unmapped_range(key, range.start, range.length());
				continue;
			}
			invalidate_watched_attachment(found->second);
		}
		remove_watched_surface(key);
	}
	invalidate_context_textures(range.start, range.length());
	invalidate_context_surfaces(range.start, range.length());
}

bool D3D12GSRender::begin_cpu_memory_access(u32 address, u32 length)
{
	// There can be no GPU-owned guest surfaces before renderer startup.
	if (!m_ctx->rsxthr->rsx_thread_running) return false;
	return request_surface_memory(address, length, true, true);
}

void D3D12GSRender::end_cpu_memory_access() noexcept
{
	m_cpu_access_queue.release();
}

bool D3D12GSRender::request_surface_memory(u32 address, u32 length, bool write, bool lease)
{
	if (!length || (!lease && m_guest_pages.surface_hits(address, length).empty())) return false;
	if (m_ctx->rsxthr->is_current_thread()) { synchronize_surface_memory(address, length, write); return false; }
	// The faulting guest CPU must not retain the VM lock while waiting for RSX.
	vm::temporary_unlock();
	auto& offloader = g_fxo->get<rsx::dma_manager>();
	const bool offloader_fault = offloader.is_current_thread();
	if (offloader_fault) offloader.set_mem_fault_flag();
	struct offloader_recovery
	{
		rsx::dma_manager& manager;
		bool active;
		~offloader_recovery() { if (active) manager.clear_mem_fault_flag(); }
	} recovery{offloader, offloader_fault};
	return m_cpu_access_queue.submit(address, length, write, lease, [&]
	{
		m_ctx->rsxthr->raise_backend_interrupt();
		thread_ctrl::notify(static_cast<named_thread<rsx::thread>&>(*m_ctx->rsxthr));
	});
}

void D3D12GSRender::on_pause_request()
{
	m_cpu_access_queue.notify_control();
}

void D3D12GSRender::process_surface_requests()
{
    m_deferred_blits.collect();
	m_cpu_access_queue.pump([&](u32 address, u32 length, bool write)
	{
		synchronize_surface_memory(address, length, write, 0, true);
	}, [&]
	{
		if (m_ctx->rsxthr->external_interrupt_lock)
		{
			m_ctx->rsxthr->wait_pause();
		}
	});
}

void D3D12GSRender::watch_bound_surfaces(bool dirty, std::optional<clear_surface_writes> clear)
{
	d3d12::set_sample_positions(m_device.Get(), get_current_resource_storage().command_list.Get(), m_active_sample_pattern);
	const auto capture_origin = [&](const rsx::framebuffer_memory_source& source,
		const utils::address_range32& range) -> std::optional<ordinary_surface_origin>
	{
		const bool main = source.is_main_for(range.start);
		if (main ? !guard_linear_main_framebuffers() :
			(!source.is_local_for(range.start) || !guard_linear_local_framebuffers()))
			return {};
		const u32 length = range.length();
		const u32 count = main ? vm::mapped_range_pin::backing_revision_count(range.start, length)
			: vm::mapped_range_pin::video_backing_revision_count(range.start, length);
		if (!count)
			return {};
		ordinary_surface_origin origin{source, range, 0, std::vector<u64>(count)};
		const vm::mapped_range_pin pin(range.start, length, true);
		if (!pin)
			return {};
		const auto mapping = m_ctx->rsxthr->read_tile_mapping();
		const bool classified = main ? mapping.matches_unowned_linear_main_range(source.offset, range)
			: mapping.matches_unowned_linear_local_range(source.offset, range);
		if (!classified)
			return {};
		const bool stamped = main ? pin.read_private_backing_revisions(range.start, length, origin.backing_revisions)
			: pin.read_private_video_backing_revisions(range.start, length, origin.backing_revisions);
		if (!stamped)
			return {};
		origin.translation_revision = mapping.translation_revision();
		return origin;
	};
	const auto watch = [&](u32 address, ID3D12Resource* image, u32 pitch, bool depth, u8 color_mask,
		d3d12::guest_z24s8_writes aspects, const rsx::framebuffer_memory_source& source)
	{
		if (!image) return;
		const bool may_write = depth ? aspects.depth || aspects.stencil_mask : color_mask != 0;
		if (dirty && may_write && !clear)
		{
			m_feedback_snapshots.invalidate(image);
			m_depth_aliases.invalidate(image);
			m_half_aliases.invalidate(image);
			m_volume_aliases.invalidate(image);
		}

		// Frame storage, not the bound context, owns recorded GPU uses.
		get_current_resource_storage().recorded_objects.hold(m_device.Get(), image);
        const u64 key = (1ull << 63) | reinterpret_cast<u64>(image);
        if (auto found = m_watched_surfaces.find(key); found != m_watched_surfaces.end())
        {
            ensure(found->second.owner == m_ctx);
            if (found->second.tiled)
            {
                ensure(depth == found->second.is_depth && !found->second.tiled->retire_after_vm_unmap &&
                    (!depth || (d3d12::common_surface_traits::tiled_integer_depth_word(found->second.depth) &&
                        (!aspects.stencil_mask || found->second.depth == rsx::surface_depth_format2::z24s8_uint))));
                if (dirty && may_write)
                {
                    if (!clear && m_current_pipeline_properties.SampleCount > 1)
                    {
                        const u32 samples = m_current_pipeline_properties.SampleCount;
                        ensure((samples == 2 || samples == 4) && found->second.tiled->write_rect &&
                            (!depth || (found->second.common->depth_pattern_matches(m_active_sample_pattern) &&
                                (found->second.depth == rsx::surface_depth_format2::z16_uint ||
                                    (found->second.depth == rsx::surface_depth_format2::z24s8_uint &&
                                     !m_current_pipeline_properties.DepthStencil.DepthEnable && !aspects.depth &&
                                     aspects.stencil_mask)))));
                        const u32 full = (1u << samples) - 1;
                        const u32 mask = m_current_pipeline_properties.SampleMask & full;
                        if (!mask) return; // A zero native sample mask cannot write.
                        if (mask != full)
                            found->second.tiled->sample_writes = d3d12::tiled_sample_writes{static_cast<u8>(samples), static_cast<u8>(mask)};
                    }
                    ensure(m_guest_pages.protect_exclusive_surface(key, d3d12::guest_protection::inaccessible));
                    found->second.mark_gpu_write(aspects, color_mask);
                }
                return;
            }
            // Keep the creation stamp immutable. Reusing an EA through a
            // different DMA source does not prove ownership of that source
            // and must never refill the stamp from the newer mapping.
            if (const auto& origin = found->second.linear_origin;
                origin && (origin->source != source || origin->range.start != address ||
                    found->second.pitch != pitch || found->second.is_depth != depth))
                found->second.linear_origin.reset();
            if (!depth && (surface_cache().m_shared_draw_color_count || surface_cache().m_shared_guest_clear))
                found->second.merged_color_view = true;
            // Resource shape and guest mapping were validated when registered.
            // Unmap/write invalidation removes the watch before reuse. Avoid
            // rescanning the same guest pages for every draw of an attachment.
            if (depth && dirty && may_write && found->second.common)
                found->second.common->note_possible_partial_depth_write(m_active_sample_pattern);
            if (dirty && may_write)
            {
                const bool already_dirty = found->second.needs_writeback();
                found->second.mark_gpu_write(aspects, color_mask);
                if (!already_dirty)
                {
                    const auto shape = image->GetDesc();
                    const u64 rows = u64(d3d12::guest_size(image).height) * (shape.SampleDesc.Count > 1 ? shape.SampleDesc.Count / 2 : 1);
                    m_guest_pages.set(key, found->second.address, u64(found->second.pitch)*rows, d3d12::guest_protection::inaccessible, true);
                }
            }
            return;
        }
		const auto desc = image->GetDesc();
		const u64 rows = u64(d3d12::guest_size(image).height) * (desc.SampleDesc.Count > 1 ? desc.SampleDesc.Count / 2 : 1);
		const u64 size = u64(pitch) * rows;
		const bool valid_size = size && size <= UINT32_MAX && size <= (1ull << 32) - address;
		const bool writable = valid_size && vm::check_addr(address, vm::page_writable, static_cast<u32>(size));
		ensure(writable);

		if (m_ctx->rsxthr->overlaps_main_memory_tile(utils::address_range32::start_length(address, static_cast<u32>(size))))
			fmt::throw_exception("D3D12 guest surface tiling/coherence is not implemented");
		const auto guest_range = utils::address_range32::start_length(address, static_cast<u32>(size));
		for (auto it = m_watched_surface_ranges.begin_range(guest_range); it != m_watched_surface_ranges.end(); ++it)
		{
			const auto other_it = m_watched_surfaces.find(it->second);
			ensure(other_it != m_watched_surfaces.end());
			const auto& other = other_it->second;
			const auto other_desc = other.resource->GetDesc();
			const u64 other_size = other.common ? other.common->guest_pitched_bytes()
				: u64(other.pitch) * d3d12::guest_size(other.resource.Get()).height * (other_desc.SampleDesc.Count > 1 ? other_desc.SampleDesc.Count / 2 : 1);
			if (u64(other.address) >= u64(address) + size || u64(address) >= u64(other.address) + other_size)
				continue;
			const auto guest = d3d12::guest_size(image);
			const auto previous = d3d12::guest_size(other.resource.Get());
			const auto runs = d3d12::guest_surface_rows(guest.width, guest.height, desc.SampleDesc.Count, pitch,
				m_framebuffer_layout.color_format, m_framebuffer_layout.depth_format, depth);
			const auto other_runs = d3d12::guest_surface_rows(previous.width, previous.height,
				other_desc.SampleDesc.Count, other.pitch, other.color, other.depth, other.is_depth);
			const auto& cache = surface_cache();
			const auto& bindings = cache.m_bound_render_targets;
			const auto in_color_group = [&](ID3D12Resource* view)
			{
				for (u8 i = 0; i < cache.m_shared_draw_color_count; ++i)
					if (bindings[cache.m_shared_draw_guest_slots[i]].second == view)
						return true;
				return false;
			};
			const auto other_view = other.resource.Get();
			const auto zeta = cache.m_bound_depth_stencil.second;
			const auto in_clear_group = [&](ID3D12Resource* view)
			{
				return view == zeta || std::any_of(bindings.begin(), bindings.end(),
					[&](const auto& binding) { return binding.second == view; });
			};
			const bool planned_clear = cache.m_shared_guest_clear && in_clear_group(image) && in_clear_group(other_view);
			const auto in_shared_group = [&](ID3D12Resource* view)
			{
				return in_color_group(view) || (cache.m_byte_disjoint_zeta && zeta == view);
			};
			const bool disjoint_pair = other.owner == m_ctx &&
				(planned_clear || (in_shared_group(image) && in_shared_group(other_view)));
			if (!runs.valid() || !other_runs.valid() ||
				(!disjoint_pair && runs.intersects(address, other_runs, other.address)))
				fmt::throw_exception("D3D12 simultaneous overlapping guest surface attachments are unsupported");
		}
		auto descriptor = surface_cache().descriptor_for(address, image, depth);
		if (descriptor)
		{
			ensure(descriptor->guest_pitched_bytes() == size);
		}
		auto& record = m_watched_surfaces[key];
		record = {image, m_ctx, m_active_sample_pattern, address, pitch, m_framebuffer_layout.color_format,
			m_framebuffer_layout.depth_format, depth, false, std::move(descriptor)};
		record.linear_origin = capture_origin(source, guest_range);
		record.merged_color_view = !depth && (surface_cache().m_shared_draw_color_count || surface_cache().m_shared_guest_clear);
		if (dirty && may_write)
			record.mark_gpu_write(aspects, color_mask);
		// A mirror participates in page protection and publication but
		// must never replace the canonical watch at the same base.
		if (!surface_cache().is_transient_color_view(image))
			m_watched_surface_ranges.emplace(guest_range, u64{key});
		m_guest_pages.set(key, address, size, record.needs_writeback()
			? d3d12::guest_protection::inaccessible : d3d12::guest_protection::readonly, true);
	};
	// Color descriptors are packed in ascending guest slot order. Use
	// the effective native mask, including RT0's shared-mask rule.
	const auto& pipeline = m_current_pipeline_properties;
	const u64 depth_key = m_tiled_attachment_keys[1];
	const bool tiled_d24 = depth_key &&
		m_watched_surfaces.at(depth_key).depth == rsx::surface_depth_format2::z24s8_uint;
	const auto& ds = pipeline.DepthStencil;
	const bool tiled_color_blocked = tiled_d24 && m_tiled_attachment_keys[0] &&
		((ds.DepthEnable && ds.DepthFunc == D3D12_COMPARISON_FUNC_NEVER) || native_stencil_blocks_color(ds));
	u32 native_slot = 0;
	for (u32 i = 0; i < 4; ++i)
	{
		if (!surface_cache().has_native_color_slot(static_cast<u8>(i)))
			continue;
		const auto [address, image] = surface_cache().m_bound_render_targets[i];
		const auto slot = pipeline.Blend.IndependentBlendEnable ? native_slot : 0;
		++native_slot;
		if (!image)
			continue;
		const u8 writes = clear ? clear->color : (dirty && !tiled_color_blocked && !surface_cache().m_shared_color_blocked_by_tests
			? pipeline.Blend.RenderTarget[slot].RenderTargetWriteMask : 0);
		watch(address, image, m_framebuffer_layout.actual_color_pitch[i], false,
			d3d12::stored_color_write_mask(m_framebuffer_layout.color_format, writes), {true, 0xff},
			m_ctx->fb.memory_sources.color[i]);
	}

	// Tiled integer D24 draws exclude depth bounds and verify both
	// stencil faces before emission. Use the same reachability logic
	// as shared RSX depth views, not all enabled stencil operations.
	const auto zeta = clear ? clear->depth_stencil :
		native_guest_zeta_writes(ds, surface_cache().m_byte_disjoint_zeta != 0 || tiled_d24);
	watch(surface_cache().m_bound_depth_stencil.first, surface_cache().m_bound_depth_stencil.second,
		m_framebuffer_layout.actual_zeta_pitch, true, 0xf, zeta, m_ctx->fb.memory_sources.zeta);
}

void D3D12GSRender::merge_byte_disjoint_color_aliases(const D3D12_RECT& scissor)
{
	const auto& bindings = surface_cache().m_bound_render_targets;
	const u8 zeta = surface_cache().m_byte_disjoint_zeta;
	const bool compare_color = surface_cache().m_equal_overlap_color_writes;
	const bool compare_zeta = surface_cache().m_equal_overlap_zeta_writes;
	const u8 zeta_writes = surface_cache().m_byte_disjoint_zeta_writes;
	ensure((zeta_writes & ~zeta) == 0 && (!compare_zeta || zeta_writes));
	const u8 color_count = surface_cache().m_shared_draw_color_count;
	const u8 count = color_count + (zeta != 0);
	ensure(color_count == surface_cache().m_bound_render_targets_config.second &&
		color_count <= 4 && count >= 2 && count <= 5);
	std::array<u64, 5> keys{};
	std::array<watched_surface*, 5> records{};
	for (u8 i = 0; i < count; ++i)
	{
		auto* image = zeta && i == color_count ? surface_cache().m_bound_depth_stencil.second :
			bindings[surface_cache().m_shared_draw_guest_slots[i]].second;
		keys[i] = (1ull << 63) | reinterpret_cast<u64>(image);
		records[i] = &m_watched_surfaces.at(keys[i]);
		records[i]->shared_writeback_pending = true;
	}

	std::array<rsx::surface_row_span, 5> grids{};
	std::array<d3d12::guest_draw_rows, 5> slices{};
	std::array<rsx::surface_byte_authority, 5> masks{}, reads{};
	std::array<u8, 5> words{};
	for (u8 i = 0; i < count; ++i)
	{
		const auto& record = *records[i];
		const auto extent = d3d12::guest_size(record.resource.Get());
		const bool z16 = record.is_depth && d3d12::shared_zeta_is_16bit(record.depth);
		const u8 color_writes = i < color_count ? surface_cache().m_byte_disjoint_color_writes[i] : 0;
		if (!record.is_depth && color_writes)
			ensure(record.pending_color == color_writes);
		const auto color = d3d12::shared_guest_color_authority(record.color, color_writes);
		words[i] = record.is_depth ? (z16 ? 2 : 4) : color.word;
		grids[i] = d3d12::guest_surface_rows(extent.width, extent.height,
			record.resource->GetDesc().SampleDesc.Count, record.pitch, record.color, record.depth, record.is_depth);
		ensure(words[i] && grids[i].row_bytes % words[i] == 0);
		slices[i] = d3d12::shared_draw_rows(record.address, grids[i], extent,
			record.resource->GetDesc().SampleDesc.Count, words[i], scissor);
		const u64 occupied = grids[i].occupied_bytes();
		if (record.is_depth)
		{
			const auto desc = record.resource->GetDesc();
			const bool exact_z16f = zeta_writes && record.depth == rsx::surface_depth_format2::z16_float &&
				desc.Width == extent.width && desc.Height == extent.height && d3d12::plan_raw_zeta_restore(m_device.Get(), desc).bytes != 0;
			ensure(zeta && i == color_count && d3d12::supports_shared_guest_zeta(record.depth, zeta_writes, exact_z16f));
			const auto native = native_guest_zeta_writes(m_current_pipeline_properties.DepthStencil, true);
			if (compare_zeta)
			{
				const bool raw_z24_restore = ((native.depth && desc.Format == DXGI_FORMAT_R24G8_TYPELESS) ||
					(!native.depth && native.stencil_mask && desc.Format == DXGI_FORMAT_R32G8X24_TYPELESS)) &&
					desc.Width == extent.width && desc.Height == extent.height &&
					d3d12::plan_raw_zeta_restore(m_device.Get(), desc).plane_count == 2;
				ensure(desc.Format == get_depth_stencil_typeless_surface_format(record.depth) &&
					d3d12::supports_equal_guest_zeta(record.depth, desc.SampleDesc.Count, native, raw_z24_restore));
			}
			if (zeta_writes)
			{
				ensure(record.pending_z24s8.byte_lanes(z16) == zeta_writes &&
					record.pending_z24s8.stencil_mask == native.stencil_mask);
			}
			masks[i] = d3d12::guest_zeta_write_authority(native, words[i]);
			const auto& cache = surface_cache();
			const u8 compared_lanes = (cache.m_shared_depth_compare_reads ? (zeta & 7) : 0) | (zeta & 8);
			reads[i] = d3d12::guest_zeta_test_authority(compared_lanes, words[i],
				cache.m_shared_stencil_compare_reads ? cache.m_shared_stencil_read_mask : 0,
				cache.m_shared_stencil_op_read_mask);
		}
		else
		{
			masks[i] = color;
			const auto& blend = m_current_pipeline_properties.Blend.RenderTarget[i];
			const u8 channels = d3d12::shared_native_blend_read_channels(record.color, blend, color_writes);
			reads[i] = d3d12::shared_blend_read_authority(record.color, channels, color.word);
		}
		const bool must_write = record.is_depth ? zeta_writes != 0 : color_writes != 0;
		const auto& slice = slices[i];
		// Validate every view before any publication, including the reads
		// needed for masked writeback and the later full-view restore.
		ensure(record.needs_writeback() == must_write && static_cast<bool>(masks[i]) == must_write &&
			occupied && occupied <= UINT32_MAX && occupied <= (1ull << 32) - record.address &&
			vm::check_addr(record.address, vm::page_readable | vm::page_writable, ::narrow<u32>(occupied)) &&
			slice.rows.valid() && slice.address >= record.address &&
			u64(slice.address - record.address) + slice.rows.occupied_bytes() <= occupied &&
			slice.packed_start + u64(slice.rows.rows - 1) * grids[i].row_bytes +
				slice.rows.row_bytes <= grids[i].packed_bytes());
	}
	if (compare_zeta && records[color_count]->depth == rsx::surface_depth_format2::z24s8_float)
	{
		// Without this full-view proof the later restore could also
		// touch depth and force a D32F decode/round trip.
		const auto depth_bytes = d3d12::guest_lane_authority(7, 4);
		for (u8 i = 0; i < color_count; ++i)
			ensure(!slices[i].rows.conflicts_masked_bits(slices[i].address, masks[i],
				grids[color_count], records[color_count]->address, depth_bytes));
	}
	for (u8 i = 0; i < count; ++i)
		for (u8 j = 0; j < i; ++j)
		{
			// Recheck destination reads against the actual scissored
			// guest views. Result agreement cannot excuse a read hazard.
			const auto& a = slices[j];
			const auto& b = slices[i];
			ensure(!a.rows.conflicts_masked_bits(a.address, masks[j], b.rows, b.address, reads[i]) &&
				!a.rows.conflicts_masked_bits(a.address, reads[j], b.rows, b.address, masks[i]));
			if (!(i < color_count ? compare_color : compare_zeta))
				ensure(!a.rows.conflicts_masked_bits(a.address, masks[j], b.rows, b.address, masks[i]));
		}

	// Download and validate every writer before modifying guest bytes or
	// clearing any dirty flag. A failed download cannot replay the
	// draw/query and cannot fall back to single-view publication.
	std::array<std::vector<std::byte>, 5> packed;
	std::array<bool, 5> stencil_only{};
	for (u8 i = 0; i < count; ++i)
	{
		if (!masks[i]) continue;
		const auto& record = *records[i];
		stencil_only[i] = record.is_depth && words[i] == 4 && zeta_writes == 8;
		if (stencil_only[i])
		{
			packed[i] = rsx::download_stencil_surface(record.resource.Get(), m_device.Get(), m_command_queue.Get(),
				m_readback_resources, get_current_resource_storage(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
				record.pattern, &m_sample_pipeline_cache);
			ensure(packed[i].size() == grids[i].packed_bytes() / 4);
			continue;
		}
		if (record.is_depth && record.depth == rsx::surface_depth_format2::z24s8_uint &&
			record.resource->GetDesc().SampleDesc.Count == 1 && !(zeta_writes & 8))
		{
			auto planes = rsx::download_depth_surface(record.resource.Get(), record.depth, m_device.Get(), m_command_queue.Get(),
				m_readback_resources, get_current_resource_storage(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
				record.pattern, &m_sample_pipeline_cache, false);
			ensure(planes[0].size() == grids[i].packed_bytes() && planes[1].empty());
			packed[i] = std::move(planes[0]);
			continue;
		}
		packed[i] = d3d12::common_surface_traits::pack_bound_guest_grid(get_current_resource_storage(),
			m_device.Get(), m_command_queue.Get(), m_readback_resources, record.resource.Get(),
			record.is_depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET,
			record.pattern, &m_sample_pipeline_cache, record.color, record.depth, record.is_depth);
		ensure(packed[i].size() == grids[i].packed_bytes());
	}
	const auto shared_result_byte = [&](u8 i, u64 guest_packed_offset)
	{
		if (stencil_only[i])
		{
			// No depth bytes in this download. Call only when the
			// intersection of both write masks includes stencil.
			ensure(guest_packed_offset % 4 == 3);
			return std::to_integer<u8>(packed[i][guest_packed_offset / 4]);
		}
		return std::to_integer<u8>(packed[i][guest_packed_offset]);
	};
	if (compare_color || compare_zeta)
		for (u8 i = 0; i < count; ++i)
			for (u8 j = 0; j < i; ++j)
			{
				if (!(i < color_count ? compare_color : compare_zeta) || !masks[i] || !masks[j])
					continue; // no packed download for a zero-write view
				const auto conflict = slices[j].rows.find_masked_disagreement(slices[j].address,
					slices[i].rows, slices[i].address,
					[&](u32, u32 x) { return masks[j].at(x); },
					[&](u32, u32 x) { return masks[i].at(x); },
					[&](u32 y, u32 x)
					{
						return shared_result_byte(j, slices[j].packed_start + u64(y) * grids[j].row_bytes + x);
					},
					[&](u32 y, u32 x)
					{
						return shared_result_byte(i, slices[i].packed_start + u64(y) * grids[i].row_bytes + x);
					});
				if (conflict)
					fmt::throw_exception("D3D12 overlapping attachment results disagree at guest byte 0x%llx "
						"(views %u and %u, mask 0x%02x, values 0x%02x vs 0x%02x); guest RAM was not changed",
						conflict.address, u32(j), u32(i), u32(conflict.mask), u32(conflict.first), u32(conflict.second));
			}
	for (u8 i = 0; i < count; ++i)
	{
		if (!masks[i]) continue;
		const auto& record = *records[i];
		const auto& slice = slices[i];
		if (stencil_only[i])
		{
			const auto committed = d3d12::commit_guest_stencil_slice(record.address, packed[i],
				grids[i], slice, record.pending_z24s8.stencil_mask);
			d3d12::runtime::surface_readback_bytes += packed[i].size();
			rsx::frame_profile::count(rsx::frame_profile::metric::d3d12_surface_writeback_bytes, committed);
			continue;
		}
		const auto publish = [&](u32 address, std::span<const std::byte> data, rsx::surface_row_span grid)
		{
			return record.is_depth
				? (words[i] == 2 ? d3d12::commit_guest_grid(address, data, grid.pitch, grid.rows, {}, 2)
					: d3d12::commit_guest_z24s8_grid(address, data, grid.pitch, grid.rows, record.pending_z24s8))
				: d3d12::commit_shared_guest_bits(address, data, grid, masks[i]);
		};
		u64 committed = 0;
		if (slice.rows.row_bytes == grids[i].row_bytes)
			committed = publish(slice.address, std::span<const std::byte>(packed[i]).subspan(slice.packed_start,
				slice.rows.packed_bytes()), slice.rows);
		else
			for (u32 y = 0; y < slice.rows.rows; ++y)
				committed += publish(::narrow<u32>(u64(slice.address) + u64(y) * slice.rows.pitch),
					std::span<const std::byte>(packed[i]).subspan(slice.packed_start + u64(y) * grids[i].row_bytes,
						slice.rows.row_bytes), {slice.rows.pitch, slice.rows.row_bytes, 1});
		d3d12::runtime::surface_readback_bytes += packed[i].size();
		rsx::frame_profile::count(rsx::frame_profile::metric::d3d12_surface_writeback_bytes, committed);
	}
	std::array<u64, 5> refresh_keys{};
	u8 refresh_count = 0;
	u64 zeta_key = 0;
	auto zeta_planes = d3d12::zeta_restore_planes::all;
	const auto all_view_bits = d3d12::guest_lane_authority(1, 1);
	for (u8 i = 0; i < count; ++i)
	{
		bool refresh = static_cast<bool>(masks[i]);
		if (refresh)
			records[i]->mark_guest_current();
		// An unaffected view already equals the initial guest contents.
		// Preserve it without running another depth/sample conversion.
		// A neighboring writer can change even pixels outside this
		// view's draw clip; compare against its entire guest grid.
		for (u8 j = 0; j < count && !refresh; ++j)
			if (masks[j] && grids[i].conflicts_masked_bits(records[i]->address, all_view_bits,
				slices[j].rows, slices[j].address, masks[j]))
				refresh = true;
		if (refresh)
		{
			refresh_keys[refresh_count++] = keys[i];
			const auto& record = *records[i];
			if (record.is_depth && rsx::is_depth_stencil_format(record.depth))
			{
				const auto desc = record.resource->GetDesc();
				const auto extent = d3d12::guest_size(record.resource.Get());
				const auto depth_bits = d3d12::guest_lane_authority(7, 4);
				const auto stencil_bits = d3d12::guest_lane_authority(8, 4);
				bool depth_changed = false, stencil_changed = false;
				for (u8 j = 0; j < count && !(depth_changed && stencil_changed); ++j)
				{
					if (!masks[j]) continue;
					depth_changed |= grids[i].conflicts_masked_bits(record.address, depth_bits,
						slices[j].rows, slices[j].address, masks[j]);
					stencil_changed |= grids[i].conflicts_masked_bits(record.address, stencil_bits,
						slices[j].rows, slices[j].address, masks[j]);
				}
				if (depth_changed != stencil_changed && desc.Width == extent.width && desc.Height == extent.height &&
					d3d12::plan_raw_zeta_restore(m_device.Get(), desc).plane_count == 2)
				{
					zeta_key = keys[i];
					zeta_planes = depth_changed ? d3d12::zeta_restore_planes::depth_only : d3d12::zeta_restore_planes::stencil_only;
				}
			}
		}
		records[i]->shared_writeback_pending = false;
	}
	if (refresh_count)
		refresh_merged_guest_views(std::span<const u64>(refresh_keys.data(), refresh_count), zeta_key, zeta_planes);
}

void D3D12GSRender::refresh_merged_guest_views(std::span<const u64> keys, u64 zeta_key,
	d3d12::zeta_restore_planes planes)
{
	// Guest RAM is now authoritative. If a native restore fails, retire
	// the entire affected set. Unaffected views remain valid.
	try
	{
		std::vector<u64> preserved;
		for (const auto& [key, record] : m_watched_surfaces)
			if (std::find(keys.begin(), keys.end(), key) == keys.end())
				preserved.push_back(key);
		for (const auto key : keys)
		{
			const auto& record = m_watched_surfaces.at(key);
			const auto shape = record.resource->GetDesc();
			const auto rows = d3d12::guest_size(record.resource.Get()).height * (shape.SampleDesc.Count > 1 ? shape.SampleDesc.Count / 2 : 1);
			const u32 length = ::narrow<u32>(u64(record.pitch) * rows);
			invalidate_context_textures(record.address, length);
		}
		restore_bound_surfaces(preserved, zeta_key, planes);
		for (const auto key : keys)
		{
			const auto& record = m_watched_surfaces.at(key);
			const auto shape = record.resource->GetDesc();
			const auto rows = d3d12::guest_size(record.resource.Get()).height * (shape.SampleDesc.Count > 1 ? shape.SampleDesc.Count / 2 : 1);
			m_guest_pages.set(key, record.address, u64(record.pitch) * rows, d3d12::guest_protection::readonly, true);
		}
	}
	catch (...)
	{
		m_targets_bound = false;
		m_targets_dirty = true;
		for (const auto key : keys)
		{
			if (const auto found = m_watched_surfaces.find(key); found != m_watched_surfaces.end())
			{
				auto* image = found->second.resource.Get();
				m_feedback_snapshots.invalidate(image);
				m_depth_aliases.invalidate(image);
				m_half_aliases.invalidate(image);
				m_volume_aliases.invalidate(image);
				invalidate_watched_attachment(found->second);
				remove_watched_surface(key);
			}
		}
		throw;
	}
}

ID3D12Resource* D3D12GSRender::volume_alias_source(u32 address,u32 width,u32 height,u32 depth,u32 pitch)
{
    auto* image=surface_cache().get_texture_from_render_target_if_applicable(address);
    if(!image)return nullptr;
    const auto guest=d3d12::guest_size(image);const auto desc=image->GetDesc();
    // Pure lookup: scaled or stale views must not trigger a synchronous
    // readback during descriptor allocation. The draw prepass handles RAM.
    if(guest.width!=desc.Width||guest.height!=desc.Height)
        return nullptr;
    const auto found=m_watched_surfaces.find((1ull<<63)|reinterpret_cast<u64>(image));
    if(found==m_watched_surfaces.end() || found->second.address!=address || found->second.blit_view_stale)
        return nullptr;
    return d3d12::volume_alias_supported(desc,width,height,depth,pitch,found->second.pitch)?image:nullptr;
}

bool D3D12GSRender::writeback_color_through_dma(const watched_surface& record,
	D3D12_RESOURCE_STATES state, u64& copied_bytes)
{
	static const bool enabled = []
	{
		const auto* value = std::getenv("RSX_D3D12_SURFACE_DMA");
		return value && value[0] == '1' && !value[1];
	}();
	if (!enabled || record.is_depth || !record.common || record.pending_blit)
		return false;
	const auto authority = d3d12::exact_guest_color_authority(record.color, record.resource.Get(), record.pending_color);
	if (authority.valid() && !authority.full())
		return false; // whole-footprint DMA cannot publish a masked grid
	const auto& surface = *record.common;
	const auto desc = surface.image()->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.Format != get_color_surface_format(record.color) ||
		desc.SampleDesc.Count != 1 || desc.MipLevels != 1 || desc.DepthOrArraySize != 1 ||
		desc.Width != surface.get_surface_width() || desc.Height != surface.get_surface_height() ||
		d3d12::attachment_state(surface.use()) != state)
		return false;

	constexpr u32 block_size = d3d12::surface_dma_block_size;
	const u32 block_base = record.address & ~(block_size - 1);
	const u32 offset = record.address - block_base;
	if (offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT)
		return false;
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
	UINT rows = 0;
	UINT64 row_bytes = 0, total = 0, padded_end = 0;
	m_device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, &rows, &row_bytes, &total);
	const rsx::surface_row_span layout{record.pitch, surface.native_pitch, surface.guest_rows()};
	const auto component = d3d12::guest_color_component_bytes(record.color);
	auto* staging = m_readback_resources.get_heap();
	if (!layout.valid() || !component || layout.row_bytes % component || footprint.Offset || footprint.Footprint.Format != desc.Format ||
		footprint.Footprint.RowPitch != layout.pitch || footprint.Footprint.Depth != 1 ||
		rows != layout.rows || row_bytes != layout.row_bytes || total != layout.occupied_bytes() ||
		!d3d12::format_contract::checked_footprint(footprint, rows, row_bytes, total, padded_end) ||
		padded_end > block_size - offset || !staging || staging->GetDesc().Width < total ||
		!vm::check_addr(record.address, vm::page_writable, ::narrow<u32>(total)))
		return false;

	auto& storage = get_current_resource_storage();
	const auto range = utils::address_range32::start_length(record.address, ::narrow<u32>(total));
	const auto write_from = [&](auto& map, auto batch)
	{
		const auto transfer_range = map.with_range(batch, range).get(range);
		const auto dma = std::get<0>(transfer_range);
		const auto dma_offset = std::get<1>(transfer_range);
		ensure(dma && dma_offset == offset && u64(dma_offset) + padded_end <= dma->size());
		// Always refresh source pixels. A cached allocation is not proof that
		// its previous bytes match this surface's latest writes.
		const auto ticket = map.begin_write(range);
        const d3d12::transfer_transform transform{UINT(desc.Width),desc.Height,1,
            component==4?d3d12::transfer_codec::swap32:component==2?d3d12::transfer_codec::swap16:d3d12::transfer_codec::copy,layout.pitch};
        const auto conversion=d3d12::prepare_gpu_transfer(m_device.Get(),footprint,rows,row_bytes,total,transform);
		auto* commands = storage.command_list.Get();
		storage.recorded_objects.hold(m_device.Get(), surface.image());
		storage.recorded_objects.hold(m_device.Get(), dma->resource.Get());
		storage.recorded_objects.hold(m_device.Get(), staging);

		D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
		src.pResource = surface.image();
		src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		dst.pResource = dma->resource.Get();
		dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		dst.PlacedFootprint = footprint;
		dst.PlacedFootprint.Offset = dma_offset;
		D3D12_RESOURCE_BARRIER src_barrier = CD3DX12_RESOURCE_BARRIER::Transition(src.pResource, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
		d3d12::barriers::record(commands, 1, &src_barrier);
		commands->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
		std::swap(src_barrier.Transition.StateBefore, src_barrier.Transition.StateAfter);
		d3d12::barriers::record(commands, 1, &src_barrier);

		D3D12_RESOURCE_BARRIER dma_barrier = CD3DX12_RESOURCE_BARRIER::Transition(dma->resource.Get(),
			D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
		d3d12::barriers::record(commands, 1, &dma_barrier);
		commands->CopyBufferRegion(conversion->input.Get(),0,dma->resource.Get(),dma_offset,total);
        d3d12::record_gpu_transfer(commands,*conversion);
        commands->CopyBufferRegion(staging,0,conversion->output.Get(),0,total);
		std::swap(dma_barrier.Transition.StateBefore, dma_barrier.Transition.StateAfter);
		d3d12::barriers::record(commands, 1, &dma_barrier);
		storage.pending_gpu_work = true;
		storage.close("surface_dma_writeback");
		storage.execute(m_command_queue.Get());
		wait_for_command_queue(m_device.Get(), m_command_queue.Get());
		storage.set_new_command_list(true);

		// No CPU guest bytes are published until the queue and the common
		// DMA generation both agree. Never copy pitch padding into guest RAM.
		ensure(map.is_current(ticket));
		const D3D12_RANGE read{0, static_cast<SIZE_T>(total)};
		void* mapped = nullptr;
		CHECK_HRESULT(staging->Map(0, &read, &mapped));
		auto* guest = vm::get_super_ptr<std::byte>(record.address);
		layout.for_each_texel_run(0, total, [&](u64 pitched, u64, u64 bytes)
		{
			std::memcpy(guest + pitched, static_cast<const std::byte*>(mapped) + pitched, bytes);
		});
		const D3D12_RANGE no_writes{0, 0};
		staging->Unmap(0, &no_writes);
		ensure(map.stamp_ordered_write(ticket));
		copied_bytes = layout.packed_bytes();
		rsx::frame_profile::count(rsx::frame_profile::metric::d3d12_readback_cpu_payload_bytes, copied_bytes);
		return true;
	};

	// When the descriptor belongs to the common store, DMA follows
	// that same owner's generation and invalidation (even if detached).
	if (record.owner && record.owner->resources)
	{
		auto& cache = static_cast<d3d12::context_resources&>(*record.owner->resources).surfaces;
		if (auto* store = cache.common_owners(); store && store->lookup(record.address, false).get() == record.common.get())
			return write_from(store->writeback_dma(block_base), d3d12::common_surface_batch{storage, m_device.Get(), &m_sample_pipeline_cache});
	}

	if (!m_surface_dma || m_surface_dma_base != block_base)
	{
		m_surface_dma = std::make_unique<d3d12::surface_dma_map>();
		m_surface_dma_base = block_base;
	}
	return write_from(*m_surface_dma, d3d12::surface_dma_commands{storage, m_device.Get()});
}

std::optional<std::vector<u64>> D3D12GSRender::collect_stale_shared_views(std::span<const u64> group,
	std::span<const surface_writeback_plan> writes)
{
	if (writes.empty())
		return std::vector<u64>{};
	// Preflight the entire set before retiring any individual view.
	// A clean unbound view can be discarded because RAM is canonical.
	std::vector<u64> stale_views;
	{
		std::shared_lock lock(m_context_cache_mutex);
		for (const auto& [key, other] : m_watched_surfaces)
		{
			if (std::find(group.begin(), group.end(), key) != group.end())
				continue;
			auto* image = other.resource.Get();
			const auto extent = d3d12::guest_size(image);
			const auto rows = d3d12::guest_surface_rows(extent.width, extent.height, image->GetDesc().SampleDesc.Count,
				other.pitch, other.color, other.depth, other.is_depth);
			if (!rows.valid() || rows.occupied_bytes() > (1ull << 32) - other.address)
				return std::nullopt;
			const auto all_bits = d3d12::guest_lane_authority(1, 1);
			if (std::none_of(writes.begin(), writes.end(), [&](const auto& write)
				{ return write.conflicts({rows, other.address, 0}, all_bits); }))
				continue;
			const auto owner = m_context_caches.find(other.owner);
			const auto bound_in_owner = [&]
			{
				if (owner == m_context_caches.end()) return false;
				const auto& surfaces = owner->second->surfaces;
				return surfaces.m_bound_depth_stencil.second == image ||
					std::any_of(surfaces.m_bound_render_targets.begin(), surfaces.m_bound_render_targets.end(),
						[&](const auto& slot) { return slot.second == image; });
			};
			if (other.needs_writeback() || other.shared_writeback_pending || bound_in_owner())
				return std::nullopt;
			stale_views.push_back(key);
		}
	}
	return stale_views;
}

void D3D12GSRender::retire_stale_shared_views(std::span<const u64> keys)
{
	for (const auto key : keys)
	{
		const auto found = m_watched_surfaces.find(key);
		if (found == m_watched_surfaces.end())
			continue;
		const auto& other = found->second;
		ensure(!other.needs_writeback() && !other.shared_writeback_pending);
		auto* image = other.resource.Get();
		m_feedback_snapshots.invalidate(image);
		m_depth_aliases.invalidate(image);
		m_half_aliases.invalidate(image);
		m_volume_aliases.invalidate(image);
		invalidate_watched_attachment(other);
		remove_watched_surface(key);
	}
}

auto D3D12GSRender::writeback_bit_mask(const watched_surface& record, const surface_writeback_plan& plan, bool full_grid)
{
	// For a tight readback of a clip, coordinates normally start at
	// the clip itself. Only a full-grid query needs to locate that clip
	// within the retained image. An extra blit already uses full rows.
	const bool clipped_grid = full_grid && plan.clipped_blit;
	const auto rect = plan.extra_blit.rows.valid() || clipped_grid
		? record.pending_blit : d3d12::guest_color_overlay{};
	const auto word = rect ? rsx::get_format_block_size_in_bytes(record.color) : 0;
	const u64 left = u64(rect.x) * word, right = (u64(rect.x) + rect.width) * word;
	const u64 top = rect.y, bottom = u64(rect.y) + rect.height;
	return [mask = plan.mask, left, right, top, bottom, clipped_grid](u32 row, u32 byte) -> u8
	{
		if (row >= top && row < bottom && byte >= left && byte < right)
			return 0xff;
		return clipped_grid ? 0 : mask.at(byte);
	};
}

bool D3D12GSRender::preserves_bound_writeback_view(const watched_surface& owner, const surface_writeback_plan& own,
	const watched_surface& incoming, const surface_writeback_plan& write)
{
	const auto rows = watched_grid(owner);
	if (!rows.valid() || rows.occupied_bytes() > (1ull << 32) - owner.address)
		return false;
	const auto all_bits = d3d12::guest_lane_authority(1, 1);
	if (!write.conflicts({rows, owner.address, 0}, all_bits))
		return true;
	// Guest word agreement does not prove unquantized D32 values
	// equal. Keep native float depth out of a retained alias proof.
	if (owner.is_depth &&
		(owner.depth == rsx::surface_depth_format2::z16_float ||
			(owner.depth == rsx::surface_depth_format2::z24s8_float &&
				write.conflicts({rows, owner.address, 0}, d3d12::guest_lane_authority(7, 4)))))
		return false;
	const auto owner_mask = writeback_bit_mask(owner, own, true);
	const auto incoming_mask = writeback_bit_mask(incoming, write, false);
	// Shape alone is insufficient. For every foreign bit within the
	// bound view require an own bit that staging will compare for equality.
	return write.range.rows.visit_overlap(write.range.address, rows, owner.address,
		[&](rsx::surface_row_overlap run)
		{
			for (u32 byte = 0; byte < run.width; ++byte)
				if (incoming_mask(run.first_y, run.first_x + byte) & ~owner_mask(run.second_y, run.second_x + byte))
					return false;
			return true;
		});
}

bool D3D12GSRender::can_reload_bound_color_view(const watched_surface& record) const
{
	if (record.is_depth || record.owner != m_ctx || !m_ctx->resources ||
		record.shared_writeback_pending || record.blit_view_stale || record.merged_color_view ||
		!record.common || !record.common->metadata_valid() ||
		record.common->use() != d3d12::attachment_use::color_write)
		return false;
	const auto& cache = surface_cache();
	auto* image = record.resource.Get();
	if (cache.m_shared_draw_color_count || cache.m_shared_guest_clear ||
		cache.is_transient_color_view(image) ||
		std::none_of(cache.m_bound_render_targets.begin(), cache.m_bound_render_targets.end(),
			[&](const auto& binding) { return binding.first == record.address && binding.second == image; }))
		return false;
	const auto desc = image->GetDesc();
	const auto extent = d3d12::guest_size(image);
	if (desc.SampleDesc.Count != 1 || desc.Width != extent.width || desc.Height != extent.height)
		return false;
	// X8 variants share DXGI storage but do not preserve the alpha lane.
	const auto color = record.color;
	const bool exact_color = color == rsx::surface_color_format::a8r8g8b8 ||
		color == rsx::surface_color_format::b8 || color == rsx::surface_color_format::r5g6b5 ||
		color == rsx::surface_color_format::g8b8 || color == rsx::surface_color_format::x32 ||
		color == rsx::surface_color_format::w16z16y16x16 || color == rsx::surface_color_format::w32z32y32x32;
	if (!exact_color || desc.Format != get_color_surface_format(color))
		return false;
	const auto raw = d3d12::plan_raw_color_restore(m_device.Get(), desc);
	const auto grid = watched_grid(record);
	return raw.padded_bytes && grid.valid() && raw.rows == grid.rows && raw.row_bytes == grid.row_bytes;
}

d3d12::raw_zeta_restore_plan D3D12GSRender::plan_bound_zeta_reload(const watched_surface& record) const
{
	if (!record.is_depth || record.owner != m_ctx || !m_ctx->resources ||
		record.shared_writeback_pending || record.blit_view_stale || record.merged_color_view ||
		!record.common || !record.common->metadata_valid() ||
		record.common->use() != d3d12::attachment_use::depth_write)
		return {};
	auto* image = record.resource.Get();
	const auto& cache = surface_cache();
	const auto& [address, bound] = cache.m_bound_depth_stencil;
	if (cache.m_shared_draw_color_count || cache.m_shared_guest_clear ||
		bound != image || address != record.address || record.common->image() != image ||
		record.common->base_addr != address || record.common->get_rsx_pitch() != record.pitch ||
		record.common->get_surface_depth_format() != record.depth)
		return {};
	const auto desc = image->GetDesc();
	const auto extent = d3d12::guest_size(image);
	if (desc.SampleDesc.Count != 1 || desc.Width != extent.width || desc.Height != extent.height)
		return {};
	const bool d16 = record.depth == rsx::surface_depth_format2::z16_uint &&
		desc.Format == DXGI_FORMAT_R16_TYPELESS;
	const bool d24 = record.depth == rsx::surface_depth_format2::z24s8_uint &&
		desc.Format == DXGI_FORMAT_R24G8_TYPELESS;
	const bool d24f = record.depth == rsx::surface_depth_format2::z24s8_float &&
		desc.Format == DXGI_FORMAT_R32G8X24_TYPELESS;
	const bool d16f = record.depth == rsx::surface_depth_format2::z16_float &&
		desc.Format == DXGI_FORMAT_R32_TYPELESS;
	if (!d16 && !d24 && !d24f && !d16f)
		return {};
	const auto raw = d3d12::plan_raw_zeta_restore(m_device.Get(), desc);
	return raw.bytes && raw.depth_word == (d16 ? 2u : 4u) && raw.plane_count == ((d16 || d16f) ? 1u : 2u)
		? raw : d3d12::raw_zeta_restore_plan{};
}

D3D12GSRender::prepared_bound_alias_reload D3D12GSRender::reserve_bound_alias_reload(
	const watched_surface& record, UINT64& budget, bool full_float_zeta)
{
	prepared_bound_alias_reload result{};
	if (!record.is_depth)
	{
		if (can_reload_bound_color_view(record))
			result.color = d3d12::reserve_color_reload(m_device.Get(), record.resource.Get(), budget);
		return result;
	}
	const auto plan = plan_bound_zeta_reload(record);
	result.zeta_planes = record.depth == rsx::surface_depth_format2::z24s8_float && !full_float_zeta
		? d3d12::zeta_restore_planes::stencil_only : d3d12::zeta_restore_planes::all;
	const auto bytes = d3d12::raw_zeta_upload_bytes(plan, result.zeta_planes);
	if (!bytes || bytes > budget)
		return {};
	result.zeta_upload = d3d12::allocate_surface_reload_upload(m_device.Get(), bytes);
	result.zeta_destination = record.resource;
	budget -= bytes;
	return result;
}

void D3D12GSRender::reload_bound_alias_view(watched_surface& record, const prepared_bound_alias_reload& prepared)
{
	auto* image = record.resource.Get();
	const bool stencil_only = record.is_depth && prepared.zeta_planes == d3d12::zeta_restore_planes::stencil_only;
	auto& storage = get_current_resource_storage();
	if (!record.is_depth)
	{
		const auto& color = prepared.color;
		ensure(color.destination.Get() == image);
        const auto bytes=d3d12::snapshot_guest_grid(image,record.address,record.pitch,record.color,record.depth,false);
        const auto source=d3d12::describe_guest_source(image,bytes,record.color,record.depth,false);
        auto converted=d3d12::prepare_gpu_upload(m_device.Get(),source,source.codec,color.plan.placed.Footprint.Width,
            color.plan.placed.Footprint.Height,UINT(color.plan.row_bytes/color.plan.placed.Footprint.Width),color.plan.placed.Footprint.RowPitch,color.upload.Get());
        auto retained=std::make_shared<d3d12::restored_surface>();retained->converted[0]=converted;storage.temporary_passes.push_back(retained);
        storage.recorded_objects.hold(m_device.Get(),image);
        d3d12::record_gpu_transfer(storage.command_list.Get(),*converted);
        d3d12::record_raw_color_copy(storage.command_list.Get(),image,converted->output.Get(),color.plan.placed);
		storage.pending_gpu_work = true;
	}
	else
	{
		const bool float_zeta = record.depth == rsx::surface_depth_format2::z16_float ||
			record.depth == rsx::surface_depth_format2::z24s8_float;
		// For Z16F the shared decoder expands E4M12 into the native
		// D32 plane. A reserved upload enforces the validated raw path.
		ensure(prepared.zeta_destination.Get() == image && prepared.zeta_upload.Get());
		d3d12::common_surface_traits::record_bound_guest_load(storage, m_device.Get(),
			image, record.address, record.pitch, record.color, record.depth, true, &m_sample_pipeline_cache,
			{}, {}, prepared.zeta_planes, !float_zeta, prepared.zeta_upload.Get());
	}
	if (!stencil_only)
		record.common->note_full_depth_initialization(record.pattern);
	m_feedback_snapshots.invalidate(image);
	m_depth_aliases.invalidate(image);
	m_half_aliases.invalidate(image);
	m_volume_aliases.invalidate(image);
	record.common->record_guest_visibility();
	record.alias_stencil_reload_pending = false;
	record.blit_view_stale = false;
}

void D3D12GSRender::reconcile_unbound_stale_blit_view(u64 key, bool sampled_conflict)
{
	const auto found = m_watched_surfaces.find(key);
	if (found == m_watched_surfaces.end())
		return;
	const auto& source = found->second;
	const auto unbound_here = [&](const watched_surface& record)
	{
		if (record.owner != m_ctx)
			return false;
		auto* image = record.resource.Get();
		const auto& cache = surface_cache();
		return cache.m_bound_depth_stencil.second != image &&
			std::none_of(cache.m_bound_render_targets.begin(), cache.m_bound_render_targets.end(),
				[image](const auto& binding) { return binding.second == image; });
	};
	if ((!source.blit_view_stale && !sampled_conflict) || source.owner != m_ctx)
		return;

	const bool reload_bound_source = !unbound_here(source);
	if (source.is_depth && (!sampled_conflict || !reload_bound_source))
		return;
	const auto can_reload_bound_view = [&](const watched_surface& record)
	{
		return sampled_conflict && (record.is_depth ? plan_bound_zeta_reload(record).bytes != 0
			: can_reload_bound_color_view(record));
	};
	if (reload_bound_source && !can_reload_bound_view(source))
		return;

	const auto grid_of = [](const watched_surface& record)
	{
		auto* image = record.resource.Get();
		const auto extent = d3d12::guest_size(image);
		return d3d12::guest_surface_rows(extent.width, extent.height, image->GetDesc().SampleDesc.Count,
			record.pitch, record.color, record.depth, record.is_depth);
	};
	const auto rows = grid_of(source);
	if (!rows.valid() || rows.occupied_bytes() > (1ull << 32) - source.address)
		return;
	const auto all_bits = d3d12::guest_lane_authority(1, 1);
	const d3d12::guest_draw_rows sampled{rows, source.address, 0};
	std::vector<std::pair<u64, u32>> publish;
	std::vector<std::pair<u64, surface_writeback_plan>> pending;
	std::vector<u64> group{key};
	std::vector<u64> retire;
	if (!reload_bound_source)
		retire.push_back(key);
	std::vector<u64> retained_writers;
	std::vector<watched_surface*> reload;
	if (reload_bound_source)
		reload.push_back(&found->second);
	std::vector<surface_writeback_plan> writes;
	const auto schedule = [&](u64 other_key, const watched_surface& record, const surface_writeback_plan& plan)
	{
		if (record.owner != m_ctx || !can_publish_exact_single_sample(record, plan))
			return false;
		if (unbound_here(record))
		{
			if (other_key != key)
				retire.push_back(other_key);
		}
		else
		{
			// A bound writer can synchronize its exact bits without
			// changing its own native image, or it can be recorded for
			// an exact in-place reload after guest RAM is merged.
			if (!sampled_conflict || record.blit_view_stale)
				return false;
			// The chosen source is explicitly reloaded below. Its
			// pending bits still enter the pairwise conflict proof.
			if (other_key != key || !reload_bound_source)
				retained_writers.push_back(other_key);
		}
		publish.emplace_back(other_key, record.address);
		if (other_key != key)
			group.push_back(other_key);
		writes.push_back(plan);
		return true;
	};
	for (const auto& [other_key, record] : m_watched_surfaces)
	{
		if (!record.needs_writeback() && !record.shared_writeback_pending)
			continue;
		// Geometry alone narrows unresolved draws, but never grants
		// per-attachment authority for one of their native images.
		if (record.shared_writeback_pending)
		{
			const auto grid = grid_of(record);
			if (other_key == key || !grid.valid() || rows.intersects(source.address, grid, record.address))
				return;
		}
		const auto plan = describe_surface_writeback(record);
		if (!plan.range.rows.valid())
			return;
		pending.emplace_back(other_key, plan);
		if ((other_key == key || plan.conflicts(sampled, all_bits)) && !schedule(other_key, record, plan))
			return;
	}

	// A planned write can reach a second dirty view that did not overlap
	// the original stale source. Include that owner before publication or
	// decline the entire batch. Each added owner gets one closure step.
	for (usz i = 0; i < writes.size(); ++i)
	{
		for (const auto& [other_key, plan] : pending)
		{
			if (std::find(group.begin(), group.end(), other_key) != group.end())
				continue;
			const auto& record = m_watched_surfaces.at(other_key);
			const auto grid = grid_of(record);
			if (!grid.valid() || grid.occupied_bytes() > (1ull << 32) - record.address)
				return;
			if (writes[i].conflicts({grid, record.address, 0}, all_bits) && !schedule(other_key, record, plan))
				return;
		}
	}
	for (usz i = 0; i < publish.size(); ++i)
		for (const auto& [other_key, plan] : pending)
		{
			if (publish[i].first == other_key || !writes[i].conflicts(plan))
				continue;
			// Only owners inside this batch can supply a staged comparison.
			if (std::none_of(publish.begin(), publish.end(), [other_key](const auto& entry)
					{ return entry.first == other_key; }) ||
				!can_compare_exact_writebacks(m_watched_surfaces.at(publish[i].first), writes[i],
					m_watched_surfaces.at(other_key), plan))
				return;
		}

	// An earlier candidate may already have removed the conflict.
	// Do not evict an otherwise current texture just because it was on
	// the preflight list before other reconciliations ran.
	if (sampled_conflict && !source.blit_view_stale && std::none_of(publish.begin(), publish.end(),
		[key](const auto& entry) { return entry.first != key; }))
		return;

	// A bound writer stays valid only if every foreign bit that
	// intersects its full image is also in its own exact write mask.
	// Otherwise an eligible bound view must be reloaded. In both
	// cases the staged comparison must prove all shared bits agree.
	for (const auto retained : retained_writers)
	{
		auto& owner = m_watched_surfaces.at(retained);
		const auto entry = std::find_if(publish.begin(), publish.end(),
			[retained](const auto& item) { return item.first == retained; });
		ensure(entry != publish.end());
		const auto& own = writes[entry - publish.begin()];
		for (usz i = 0; i < writes.size(); ++i)
		{
			if (publish[i].first == retained ||
				preserves_bound_writeback_view(owner, own, m_watched_surfaces.at(publish[i].first), writes[i]))
				continue;
			if (!can_reload_bound_view(owner))
				return;
			reload.push_back(&owner);
			break;
		}
	}

	// Clean bound neighbors can become stale too. Enumerate only
	// actual bindings in this context, without granting write authority.
	const auto plan_clean_reload = [&](u32 address, ID3D12Resource* image)
	{
		if (!image)
			return true;
		const u64 bound_key = (1ull << 63) | reinterpret_cast<u64>(image);
		if (std::find(group.begin(), group.end(), bound_key) != group.end())
			return true;
		const auto bound = m_watched_surfaces.find(bound_key);
		if (bound == m_watched_surfaces.end() || bound->second.address != address)
			return false;
		auto& record = bound->second;
		const auto grid = grid_of(record);
		if (!grid.valid() || grid.occupied_bytes() > (1ull << 32) - address)
			return false;
		if (std::none_of(writes.begin(), writes.end(), [&](const auto& write)
			{ return write.conflicts({grid, address, 0}, all_bits); }))
			return true;
		if (record.needs_writeback() || !can_reload_bound_view(record))
			return false;
		group.push_back(bound_key);
		reload.push_back(&record);
		return true;
	};
	if (sampled_conflict)
	{
		const auto& cache = surface_cache();
		for (const auto& [address, image] : cache.m_bound_render_targets)
			if (!plan_clean_reload(address, image))
				return;
		const auto& [address, image] = cache.m_bound_depth_stencil;
		if (!plan_clean_reload(address, image))
			return;
	}

	const watched_surface* full_float_zeta = nullptr;
	for (const auto* record : reload)
	{
		if (!record->is_depth || record->depth != rsx::surface_depth_format2::z24s8_float)
			continue;
		const d3d12::guest_draw_rows float_grid{grid_of(*record), record->address, 0};
		const auto float_depth_lanes = d3d12::guest_lane_authority(7, 4);
		// Match guest byte phases, not producer channel names. If
		// depth is affected, the exact batch must prove the whole
		// plane from staged bits alone, with no CPU baseline.
		if (std::any_of(writes.begin(), writes.end(), [&](const auto& write)
			{ return write.conflicts(float_grid, float_depth_lanes); }))
		{
			if (full_float_zeta)
				return; // at most one eligible local DSV
			full_float_zeta = record;
		}
	}

	// Unbound writers may invalidate one another even with disjoint
	// writes. Retire only those views after committing the exact masks.
	auto stale = collect_stale_shared_views(group, writes);
	if (!stale)
		return;
	try
	{
		// Allocate against a single batch budget before changing any
		// guest bytes. Readback may rotate the command list, so pin the
		// buffers only in the epoch that records their actual copies.
		std::vector<prepared_bound_alias_reload> prepared;
		prepared.reserve(reload.size());
		UINT64 upload_budget = 128ull * 1024 * 1024;
		for (const auto* target : reload)
		{
			auto entry = reserve_bound_alias_reload(*target, upload_budget, target == full_float_zeta);
			if (!entry)
				return;
			prepared.push_back(std::move(entry));
		}
		auto retiring = retire;
		retiring.insert(retiring.end(), stale->begin(), stale->end());
		if (!publish_exact_surface_batch(publish, reload, true, retiring, nullptr,
			exact_batch_scope::single_sample, full_float_zeta, float_zeta_reload_scope::staged_only))
			return;
		// These identities are unbound and disjoint from reload.
		// Retire them before a reload allocation can fail.
		retire_stale_shared_views(retire);
		retire_stale_shared_views(*stale);
		for (usz i = 0; i < reload.size(); ++i)
			reload_bound_alias_view(*reload[i], prepared[i]);
	}
	catch (...)
	{
		// No future draw may reuse the old bound image if only RAM was
		// updated. Force the framebuffer path to restore it on retry.
		if (std::any_of(reload.begin(), reload.end(),
			[](const watched_surface* record) { return record->blit_view_stale; }))
		{
			m_targets_dirty = true;
			m_ctx->graphics_state |= rsx::pipeline_state::rtt_config_dirty |
				rsx::pipeline_state::fragment_program_state_dirty | rsx::pipeline_state::vertex_program_state_dirty;
		}
		throw;
	}
}

bool D3D12GSRender::can_stage_exact_surface_batch(std::span<const std::pair<u64, u32>> publish, exact_batch_scope scope) const
{
	return publish.size() > 1 && std::all_of(publish.begin(), publish.end(), [&](const auto& entry)
	{
		const auto& record = m_watched_surfaces.at(entry.first);
		return record.address == entry.second && record.needs_writeback() &&
			can_publish_in_exact_batch(record, describe_surface_writeback(record), scope);
	});
}

void D3D12GSRender::require_exact_surface_batch(std::span<const std::pair<u64, u32>> publish,
	std::span<const u64> stale_views, const char* operation, exact_batch_scope scope,
	std::span<watched_surface* const> reload, const watched_surface* full_float_zeta,
	float_zeta_reload_scope float_scope)
{
	exact_surface_disagreement disagreement{};
	if (publish_exact_surface_batch(publish, reload, true, stale_views, &disagreement, scope, full_float_zeta, float_scope))
		return;
	if (const auto& bits = disagreement.bits; bits)
		fmt::throw_exception("D3D12 %s: pending writes disagree at guest byte 0x%llx "
			"(surface bases 0x%08x and 0x%08x, mask 0x%02x, values 0x%02x vs 0x%02x); guest RAM was not changed",
			operation, bits.address, disagreement.first_base, disagreement.second_base,
			u32(bits.mask), u32(bits.first), u32(bits.second));
	fmt::throw_exception("D3D12 %s could not publish its exact surface batch", operation);
}

bool D3D12GSRender::publish_exact_surface_batch(std::span<const std::pair<u64, u32>> publish,
	std::span<watched_surface* const> reload, bool compare_staged_bits, std::span<const u64> stale_views,
	exact_surface_disagreement* disagreement, exact_batch_scope scope, const watched_surface* full_float_zeta,
	float_zeta_reload_scope float_scope)
{
	if (disagreement)
		*disagreement = {};
	if (full_float_zeta && (!compare_staged_bits || !full_float_zeta->is_depth ||
		full_float_zeta->depth != rsx::surface_depth_format2::z24s8_float ||
		std::find(reload.begin(), reload.end(), full_float_zeta) == reload.end()))
		return false;
	if (scope != exact_batch_scope::single_sample && (!reload.empty() || !compare_staged_bits))
		return false;
	// Callers prove that other retained views are unaffected and
	// identify views to be retired after publication. A dirty view
	// can be marked only if its exact bits are staged in this batch.
	// This helper only marks them; it never replaces native views.
	const auto can_mark_stale_views = [&]()
	{
		for (const auto key : stale_views)
		{
			const auto found = m_watched_surfaces.find(key);
			if (found == m_watched_surfaces.end() || !found->second.owner || found->second.shared_writeback_pending)
				return false;
			const auto* record = &found->second;
			if (record->needs_writeback() &&
				std::none_of(publish.begin(), publish.end(), [&](const auto& entry)
					{ return entry.first == key && entry.second == record->address; }))
				return false;
			if (std::find(reload.begin(), reload.end(), record) != reload.end())
				return false;
		}
		return true;
	};
	if (!can_mark_stale_views())
		return false;
	std::vector<surface_writeback_plan> writes;
	writes.reserve(publish.size());
	for (const auto& [key, address] : publish)
	{
		const auto found = m_watched_surfaces.find(key);
		if (found == m_watched_surfaces.end() || found->second.address != address ||
			!found->second.needs_writeback())
			return false;
		const auto plan = describe_surface_writeback(found->second);
		if (!can_publish_in_exact_batch(found->second, plan, scope))
			return false;
		writes.push_back(plan);
	}
	// Every reload consumes the full guest grid. Even a dirty owner
	// sharing only a watched page must be in this exact batch.
	const auto reload_inputs_valid = [&]()
	{
		for (const auto* target : reload)
		{
			const auto grid = watched_grid(*target);
			const auto bytes = grid.occupied_bytes();
			if (!grid.valid() || !bytes || bytes > UINT32_MAX || bytes > (1ull << 32) - target->address ||
				!vm::check_addr(target->address, vm::page_readable, static_cast<u32>(bytes)))
				return false;
			if (target->is_depth && target->depth == rsx::surface_depth_format2::z24s8_float &&
				target != full_float_zeta)
			{
				// Stencil-only refresh must not change the guest depth
				// bytes backing the live float depth plane it preserves.
				const d3d12::guest_draw_rows view{grid, target->address, 0};
				const auto depth_bits = d3d12::guest_lane_authority(7, 4);
				if (std::any_of(writes.begin(), writes.end(),
						[&](const auto& write) { return write.conflicts(view, depth_bits); }))
					return false;
			}
			for (const auto other_key : m_guest_pages.surface_hits(target->address, static_cast<u32>(bytes)))
			{
				const auto& other = m_watched_surfaces.at(other_key);
				if (other.shared_writeback_pending || (other.needs_writeback() &&
					std::none_of(publish.begin(), publish.end(), [other_key](const auto& entry)
						{ return entry.first == other_key; })))
					return false;
			}
		}
		return true;
	};
	if (!reload_inputs_valid())
		return false;

	// Verify the host-visible guest mapping of every exact commit before
	// any producer publishes. Masked writes need both read and write
	// permissions so untouched bits can be retained.
	const auto mapped = [](const d3d12::guest_draw_rows& plane)
	{
		const auto bytes = plane.rows.occupied_bytes();
		return plane.rows.valid() && bytes && bytes <= UINT32_MAX &&
			bytes <= (1ull << 32) - plane.address &&
			vm::check_addr(plane.address, vm::page_readable | vm::page_writable, static_cast<u32>(bytes));
	};
	for (const auto& plan : writes)
		if (!mapped(plan.range) || (plan.extra_blit.rows.valid() && !mapped(plan.extra_blit)))
			return false;

	preflight_surface_retirement(publish, compare_staged_bits, scope);

	// Separate GPU readbacks from guest writes. No producer becomes
	// guest-current if a later producer fails its readback or packing.
	struct staged_writeback
	{
		d3d12::readback_payload bytes;
		u64 copied = 0;
	};
	std::vector<staged_writeback> staged;
	staged.reserve(publish.size());
	constexpr u64 staging_budget = 128ull * 1024 * 1024;
	u64 staging_bytes = 0;
	const auto stencil_only = [](const watched_surface& record)
	{
		return record.is_depth && !record.pending_z24s8.depth && record.pending_z24s8.stencil_mask;
	};
	for (usz i = 0; i < publish.size(); ++i)
	{
		const auto& record = m_watched_surfaces.at(publish[i].first);
		const u64 size = writes[i].range.rows.packed_bytes() / (stencil_only(record) ? 4 : 1);
		if (!size || size > staging_budget - staging_bytes)
			return false;
		staging_bytes += size;
	}
	// Record independent producers together. The exact batch still stages and
	// validates every producer before the first guest byte is published.
	staged.resize(publish.size());
	auto batch = std::make_shared<d3d12::surface_readback_batch>();
	auto& storage = get_current_resource_storage();
	storage.temporary_passes.push_back(batch); // Also owns resources if recording throws.
	usz group_first = 0;
	u64 group_estimate = 0;
	const auto complete_group = [&]
	{
		if (batch->planes.empty()) return;
		d3d12::profile::scope download_profiling(d3d12::profile::surface_download);
		d3d12::complete_download_planes(m_device.Get(), m_command_queue.Get(), storage.command_list.Get(), batch->planes,
			[&](auto* commands) { ensure(commands == storage.command_list.Get()); storage.execute(m_command_queue.Get()); });
		storage.set_new_command_list(true);
		auto payloads = [&]{d3d12::profile::scope collecting(d3d12::profile::surface_collect);return d3d12::map_surface_readbacks(*batch);}();
		for (usz j = 0; j < payloads.size(); ++j)
		{
			const auto& record = m_watched_surfaces.at(publish[group_first+j].first);
			ensure(payloads[j].size() == writes[group_first+j].range.rows.packed_bytes() / (stencil_only(record) ? 4 : 1));
			staged[group_first+j].bytes = std::move(payloads[j]);
		}
		group_first += payloads.size();
		group_estimate = 0;
	};
	for (usz i = 0; i < publish.size(); ++i)
	{
		const auto& record = m_watched_surfaces.at(publish[i].first);
		auto* image = record.resource.Get();
		const auto desc = image->GetDesc();
		const auto grid = watched_grid(record);
		bool bound = false;
		if (record.owner == m_ctx && m_ctx->resources)
		{
			const auto& cache = surface_cache();
			bound = cache.m_bound_depth_stencil.second == image ||
				std::any_of(cache.m_bound_render_targets.begin(), cache.m_bound_render_targets.end(),
					[image](const auto& entry) { return entry.second == image; });
		}
		const auto state = bound ? (record.is_depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET)
			: D3D12_RESOURCE_STATE_GENERIC_READ;
		const auto& plan = writes[i];
		if (desc.SampleDesc.Count > 1 && d3d12::attachment_state(record.common->use()) != state)
		{
			complete_group();
			return false;
		}
		// Bound transient growth, including compute input/output, readback and
		// sample expansion. An individually oversized surface keeps its own group.
		const u64 estimate = u64(desc.Width) * desc.Height * desc.SampleDesc.Count * (record.is_depth ? 48 : 64);
		if (!batch->packets.empty() && (batch->packets.size() >= 4 || estimate > 128ull*1024*1024 - std::min(group_estimate,128ull*1024*1024)))
			complete_group();
		d3d12::profile::download(record.address, ::narrow<u32>(u64(record.pitch) * grid.rows),
			static_cast<unsigned>(desc.Format), ::narrow<u32>(desc.Width), desc.Height, record.is_depth);
		d3d12::surface_readback_spec spec{image,state,record.color,record.depth,record.pattern,record.is_depth,
			stencil_only(record),!plan.exact_z24s8 || record.pending_z24s8.stencil_mask != 0,
			desc.SampleDesc.Count > 1 && plan.exact_z24f_depth};
		if (plan.clipped_blit)
		{
			const auto rect = record.pending_blit;
			spec.rectangle = D3D12_BOX{rect.x, rect.y, 0, rect.x+rect.width, rect.y+rect.height, 1};
		}
		d3d12::record_surface_readback(*batch,spec,m_device.Get(),m_command_queue.Get(),storage,
			m_readback_resources.get_heap(),&m_sample_pipeline_cache);
		group_estimate += estimate;
	}
	complete_group();
	storage.temporary_passes.remove_if([&](const auto& retained) { return retained.get() == batch.get(); });

	for (const auto& plan : writes)
		if (!mapped(plan.range) || (plan.extra_blit.rows.valid() && !mapped(plan.extra_blit)))
			return false;

	if (!reload_inputs_valid())
		return false;

	// Read the exact guest byte from a dense grid or its compact
	// stencil plane. Call only for bytes granted by the source mask.
	const auto staged_value = [&](usz index, u64 guest_offset, bool compact)
	{
		if (compact)
		{
			ensure(guest_offset % 4 == 3);
			guest_offset /= 4;
		}
		ensure(guest_offset < staged[index].bytes.size());
		return std::to_integer<u8>(staged[index].bytes[guest_offset]);
	};
	if (compare_staged_bits)
	{
		for (usz i = 0; i < writes.size(); ++i)
			for (usz j = 0; j < i; ++j)
			{
				const auto& a = writes[j];
				const auto& b = writes[i];
				if (!a.conflicts(b))
					continue;
				const auto& record_a = m_watched_surfaces.at(publish[j].first);
				const auto& record_b = m_watched_surfaces.at(publish[i].first);
				ensure(can_compare_exact_writebacks(record_a, a, record_b, b, scope));

				const auto mask_a = writeback_bit_mask(record_a, a, false);
				const auto mask_b = writeback_bit_mask(record_b, b, false);

				// Use the same RSX row intersection and per-word bit
				// phase as shared draws. Payloads are dense for their
				// exact grid, except stencil-only planes, with one byte
				// per packed Z24S8 guest word.
				const bool compact_a = stencil_only(record_a);
				const bool compact_b = stencil_only(record_b);
				const auto conflict = a.range.rows.find_masked_disagreement(a.range.address, b.range.rows,
					b.range.address, mask_a, mask_b,
					[&](u32 y, u32 x) { return staged_value(j, u64(y) * a.range.rows.row_bytes + x, compact_a); },
					[&](u32 y, u32 x) { return staged_value(i, u64(y) * b.range.rows.row_bytes + x, compact_b); });
				if (conflict)
				{
					if (disagreement)
						*disagreement = {conflict, record_a.address, record_b.address};
					return false; // No precedence, and no RAM has been changed.
				}
			}
	}

	if (full_float_zeta)
	{
		// Prefer a single fully covering source without allocating
		// scratch. Other writers must already have agreed on its bits.
		const auto grid = watched_grid(*full_float_zeta);
		if (!grid.valid() || grid.row_bytes % 4)
			return false;
		bool complete_unit_depth = false;
		for (usz i = 0; i < writes.size() && !complete_unit_depth; ++i)
		{
			const auto& source = m_watched_surfaces.at(publish[i].first);
			const auto& range = writes[i].range;
			if (stencil_only(source) || !range.rows.covers_rows(range.address, grid, full_float_zeta->address, 4))
				continue;
			const auto mask = writeback_bit_mask(source, writes[i], false);
			complete_unit_depth = range.rows.visit_overlap(range.address, grid, full_float_zeta->address,
				[&](rsx::surface_row_overlap run)
				{
					const auto base = u64(run.first_y) * range.rows.row_bytes + run.first_x;
					for (u32 x = 0; x < run.width; x += 4)
					{
						u32 word = 0;
						for (u32 byte = 0; byte < 3; ++byte)
						{
							if (mask(run.first_y, run.first_x + x + byte) != 0xff)
								return false;
							word = (word << 8) | staged_value(i, base + x + byte, false);
						}
						if (!d3d12::raw_d32_depth_word_in_unit_range(word << 7))
							return false;
					}
					return true;
				});
		}
		if (!complete_unit_depth)
		{
			// Prove the union of the already-compared writes. A
			// missing bit can come only from a protected, current
			// guest baseline verified after all GPU readbacks.
			struct depth_proof_word { u32 value = 0, mask = 0; };
			constexpr u64 scratch_limit = 32ull * 1024 * 1024;
			const auto texels = grid.packed_bytes() / 4;
			if (writes.size() > 64 || texels > std::min(scratch_limit, staging_budget - staging_bytes) / sizeof(depth_proof_word))
				return false;
			std::vector<depth_proof_word> depth(static_cast<usz>(texels));
			u64 scan_budget = 128ull * 1024 * 1024;
			for (usz i = 0; i < writes.size(); ++i)
			{
				const auto& writer = m_watched_surfaces.at(publish[i].first);
				const auto& write = writes[i];
				const auto& range = write.range;
				const auto mask = writeback_bit_mask(writer, write, false);
				const bool compact = stencil_only(writer);
				if (!range.rows.visit_overlap(range.address, grid, full_float_zeta->address,
					[&](rsx::surface_row_overlap run)
					{
						if (run.width > scan_budget)
							return false;
						scan_budget -= run.width;
						const u64 src_base = u64(run.first_y) * range.rows.row_bytes;
						const u64 dst_base = u64(run.second_y) * (grid.row_bytes / 4);
						for (u32 k = 0; k < run.width; ++k)
						{
							const u32 src_x = run.first_x + k, dst_x = run.second_x + k;
							const u32 lane = dst_x % 4;
							if (lane == 3)
								continue; // not a depth byte in the destination
							const u8 bits = mask(run.first_y, src_x);
							if (!bits)
								continue;
							const auto shift = (2 - lane) * 8;
							const auto authority = u32(bits) << shift;
							const auto value = u32(staged_value(i, src_base + src_x, compact)) << shift;
							auto& word = depth[dst_base + dst_x / 4];
							if ((word.value ^ value) & word.mask & authority)
								return false;
							word.value |= value & authority;
							word.mask |= authority;
						}
						return true;
					}))
					return false;
			}
			const bool needs_baseline = std::any_of(depth.begin(), depth.end(),
				[](const auto& word) { return word.mask != 0xffffff; });
			if (needs_baseline)
			{
				if (float_scope != float_zeta_reload_scope::queued_cpu_baseline)
					return false;
				const auto& target = *full_float_zeta;
				const auto key = (1ull << 63) | reinterpret_cast<u64>(target.resource.Get());
				const auto found = m_watched_surfaces.find(key);
				// This mode is entered only from the queued read pump.
				// Older CPU leases may write while another job is being
				// serviced, so page tracking alone is not sufficient.
				// Reload input validation above includes every pending
				// surface watch on these pages in the staged batch.
				if (found == m_watched_surfaces.end() || &found->second != &target ||
					target.owner != m_ctx || target.needs_writeback() || target.shared_writeback_pending ||
					target.blit_view_stale || !target.common || target.common->dirty() ||
					!m_cpu_access_queue.can_read_protected_guest_baseline() ||
					!m_guest_pages.protects_surface_writes(key, target.address, grid.occupied_bytes()))
					return false;

				const auto* baseline = vm::get_super_ptr<const u8>(target.address);
				for (u32 y = 0; y < grid.rows; ++y)
				{
					const auto* row = baseline + u64(y) * grid.pitch;
					for (u32 x = 0; x < grid.row_bytes; x += 4)
					{
						auto& word = depth[u64(y) * (grid.row_bytes / 4) + x / 4];
						if (word.mask == 0xffffff)
							continue;
						for (u32 byte = 0; byte < 3; ++byte)
						{
							const auto shift = (2 - byte) * 8;
							const auto missing = 0xffu << shift & ~word.mask;
							if (missing)
								word.value |= (u32(row[x + byte]) << shift) & missing;
						}
					}
				}
			}
			if (std::any_of(depth.begin(), depth.end(), [](const auto& word)
				{ return !d3d12::raw_d32_depth_word_in_unit_range(word.value << 7); }))
				return false;
		}
	}

    d3d12::profile::scope publishing(d3d12::profile::surface_publish);
	// Do not leave a clean native alias usable after a fault during
	// publication. Don't change visibility if staging or comparison
	// declined, and don't withdraw the object until the caller retires it.
	if (!can_mark_stale_views())
		return false;
	for (const auto key : stale_views)
		note_blit_view_stale(key);

	// Mark all affected attachments before the first commit; the caller
	// clears a mark only after recording that image's reload.
	for (auto* target : reload)
	{
		target->blit_view_stale = true;
		m_scene_capture.invalidate_if_pinned(target->resource.Get());
		target->alias_stencil_reload_pending = target != full_float_zeta &&
			target->is_depth && target->depth == rsx::surface_depth_format2::z24s8_float;
	}
	for (usz i = 0; i < publish.size(); ++i)
	{
		const auto& record = m_watched_surfaces.at(publish[i].first);
		const auto grid = watched_grid(record);
		const auto& plan = writes[i];
		auto& staged_write = staged[i];
		const auto& payload = staged_write.bytes;
		if (plan.clipped_blit)
			staged_write.copied = d3d12::commit_guest_grid(plan.range.address, payload,
				plan.range.rows.pitch, plan.range.rows.rows);
		else if (stencil_only(record))
			staged_write.copied = d3d12::commit_guest_stencil_slice(record.address, payload, grid,
				{grid, record.address, 0}, record.pending_z24s8.stencil_mask);
		else if (plan.exact_z16)
			staged_write.copied = d3d12::commit_guest_grid(record.address, payload,
				grid.pitch, grid.rows, {}, 2);
		else if (record.is_depth)
			staged_write.copied = d3d12::commit_guest_z24s8_grid(record.address, payload,
				grid.pitch, grid.rows, record.pending_z24s8);
		else
		{
			const auto rect = record.pending_blit;
			if (rect)
				staged_write.copied = d3d12::commit_guest_blit_rect(record.address, payload, grid, rect,
					rsx::get_format_block_size_in_bytes(record.color));
			if (!rect || record.pending_color)
				staged_write.copied += d3d12::commit_guest_color_grid(record.address, payload, grid.pitch,
					grid.rows, record.color, record.resource.Get(), record.pending_color, rect);
		}
	}
	for (usz i = 0; i < publish.size(); ++i)
	{
		const auto other_key = publish[i].first;
		auto& record = m_watched_surfaces.at(other_key);
		const u32 rows = watched_grid(record).rows;
		finish_guest_writeback(record, rows, staged[i].bytes.size(), staged[i].copied);
		m_guest_pages.set(other_key, record.address, u64(record.pitch) * rows, d3d12::guest_protection::readonly, true);
	}
	return true;
}

D3D12GSRender::surface_writeback_plan D3D12GSRender::describe_surface_writeback(const watched_surface& record) const
{
	ensure(!record.tiled); // generic writeback plans describe only linear guest addresses
	auto* image = record.resource.Get();
	const auto desc = image->GetDesc();
	const auto guest = d3d12::guest_size(image);
	const auto samples = desc.SampleDesc.Count;
	const auto full = d3d12::guest_surface_rows(guest.width, guest.height, samples, record.pitch,
		record.color, record.depth, record.is_depth);
	if (!full.valid() || full.occupied_bytes() > (1ull << 32) - record.address)
		return {};
	surface_writeback_plan plan;
	plan.range = {full, record.address, 0};
	plan.mask = d3d12::guest_lane_authority(1, 1);
	const bool float_msaa_z24 = record.is_depth && record.depth == rsx::surface_depth_format2::z24s8_float &&
		(samples == 2 || samples == 4) && desc.Format == DXGI_FORMAT_R32G8X24_TYPELESS &&
		(record.pending_z24s8.depth || record.pending_z24s8.stencil_mask);
	const bool int_msaa_z24 = record.is_depth && record.depth == rsx::surface_depth_format2::z24s8_uint &&
		(samples == 2 || samples == 4) && desc.Format == DXGI_FORMAT_R24G8_TYPELESS &&
		(record.pending_z24s8.depth || record.pending_z24s8.stencil_mask);
	plan.masked_msaa_z24 = float_msaa_z24 || int_msaa_z24;
	if (plan.masked_msaa_z24)
		plan.mask = d3d12::guest_zeta_write_authority(record.pending_z24s8, 4);
	// Both float-depth backings need an exact native sample grid
	// and transition history before using a per-sample SRV.
	const auto exact_msaa_zeta_grid = [&]
	{
		const auto& common = record.common;
		return d3d12::allow_shared_msaa() && (samples == 2 || samples == 4) &&
			desc.Width <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION / 2 &&
			desc.Height <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION / (samples / 2) &&
			desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.MipLevels == 1 &&
			desc.DepthOrArraySize == 1 && (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) &&
			!(desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) &&
			common && common->metadata_valid() && !common->dirty() &&
			common->is_depth_surface() && common->image() == image &&
			common->base_addr == record.address && common->get_rsx_pitch() == record.pitch &&
			common->get_surface_depth_format() == record.depth &&
			common->get_spp() == samples && common->requested_sample_pattern() == record.pattern &&
			common->guest_rows() == full.rows && common->depth_pattern_matches(record.pattern);
	};
	const auto exact_float_msaa_planes = [&]
	{
		return float_msaa_z24 && exact_msaa_zeta_grid() &&
			(!record.pending_z24s8.depth ||
			 d3d12::supports_msaa_zeta_expansion(m_device.Get(), desc.Format, 0, DXGI_FORMAT_R32_UINT)) &&
			(!record.pending_z24s8.stencil_mask ||
			 d3d12::supports_msaa_zeta_expansion(m_device.Get(), desc.Format, 1, DXGI_FORMAT_R8_UINT));
	};
	if (!record.is_depth)
	{
		const auto exact = d3d12::exact_guest_color_authority(record.color, image, record.pending_color);
		plan.exact_color = exact.valid();
		const auto clip = d3d12::native_blit_transfer_rows(image, record.address, full,
			record.color, record.pending_blit, record.is_depth);
		if (clip.rows.valid())
		{
			if (!record.pending_color)
			{
				plan.range = clip;
				plan.clipped_blit = true;
			}
			else if (plan.exact_color)
			{
				// The actual merge excludes the clip from the masked
				// part. The union is the same without that subtraction
				// because every bit inside the clip is written anyway.
				plan.mask = exact;
				if (!exact.full())
					plan.extra_blit = clip;
			}
		}
		else if (!record.pending_blit && plan.exact_color)
			plan.mask = exact;
	}
	else if (record.depth == rsx::surface_depth_format2::z16_uint &&
		(samples == 1 || ((samples == 2 || samples == 4) && record.common &&
			record.common->depth_pattern_matches(record.pattern))) &&
		desc.Width == guest.width && desc.Height == guest.height &&
		(desc.Format == DXGI_FORMAT_R16_TYPELESS || desc.Format == DXGI_FORMAT_D16_UNORM) &&
		record.pending_z24s8.depth && !record.pending_z24s8.stencil_mask)
	{
		// D16 has one unsigned guest word per sample. The shared
		// packer either swaps a native word or packs expanded samples.
		plan.exact_z16 = true;
		plan.mask = d3d12::guest_zeta_write_authority(record.pending_z24s8, 2);
	}
	else if (record.depth == rsx::surface_depth_format2::z16_float &&
		desc.Width == guest.width && desc.Height == guest.height && desc.Format == DXGI_FORMAT_R32_TYPELESS &&
		record.pending_z24s8.depth && !record.pending_z24s8.stencil_mask)
	{
		const auto raw = samples == 1 ? d3d12::plan_raw_zeta_restore(m_device.Get(), desc)
			: d3d12::raw_zeta_restore_plan{};
		// Native D32 expands to R32_FLOAT with a sample Load, not a
		// resolve or UNORM conversion. The existing downloader then
		// encodes each sample as guest E4M12, never as binary16.
		if ((raw.bytes && raw.depth_word == 4 && raw.plane_count == 1) ||
			(exact_msaa_zeta_grid() && d3d12::supports_msaa_zeta_expansion(m_device.Get(), desc.Format, 0, DXGI_FORMAT_R32_FLOAT)))
		{
			plan.exact_z16 = true;
			plan.mask = d3d12::guest_zeta_write_authority(record.pending_z24s8, 2);
		}
	}
	else if (rsx::is_depth_stencil_format(record.depth) && desc.Width == guest.width && desc.Height == guest.height &&
		(samples == 1 || ((samples == 2 || samples == 4) && record.common &&
			record.common->depth_pattern_matches(record.pattern) &&
			((record.depth == rsx::surface_depth_format2::z24s8_uint &&
			  (record.pending_z24s8.depth || (int_msaa_z24 && exact_msaa_zeta_grid() &&
			   d3d12::supports_msaa_zeta_expansion(m_device.Get(), desc.Format, 1, DXGI_FORMAT_R8_UINT)))) ||
			 exact_float_msaa_planes()))))
	{
		plan.exact_z24s8 = true;
		plan.mask = d3d12::guest_zeta_write_authority(record.pending_z24s8, 4);
		if (record.depth == rsx::surface_depth_format2::z24s8_float && record.pending_z24s8.depth)
		{
			// Admit staged D32 depth publication, not a new depth
			// reconstruction path. The ordinary packer extracts exactly
			// the guest 24-bit representation; stencil remains separate.
			if (samples == 1)
			{
				const auto raw = d3d12::plan_raw_zeta_restore(m_device.Get(), desc);
				plan.exact_z24f_depth = raw.bytes && raw.depth_word == 4 && raw.plane_count == 2;
			}
			else
				plan.exact_z24f_depth = true; // sample grid and raw D32S8 SRV checked above
		}
	}
	return plan;
}

bool D3D12GSRender::can_publish_exact_single_sample(const watched_surface& record, const surface_writeback_plan& plan)
{
	if (record.shared_writeback_pending || !plan.range.rows.valid() || record.resource->GetDesc().SampleDesc.Count != 1)
		return false;
	if (!record.is_depth)
		return plan.exact_color || plan.clipped_blit;
	if (plan.exact_z16)
		return true;
	if (!plan.exact_z24s8)
		return false;
	const auto zeta = record.pending_z24s8;
	const auto format = record.resource->GetDesc().Format;
	if (record.depth == rsx::surface_depth_format2::z24s8_float)
	{
		if (zeta.depth)
			return plan.exact_z24f_depth;
		// Stencil-only publication neither downloads nor restores depth.
		return zeta.stencil_mask &&
			(format == DXGI_FORMAT_R32G8X24_TYPELESS || format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT);
	}
	// Integer native D24 also supports exact depth at 1×.
	return record.depth == rsx::surface_depth_format2::z24s8_uint &&
		(format == DXGI_FORMAT_R24G8_TYPELESS || format == DXGI_FORMAT_D24_UNORM_S8_UINT) &&
		(zeta.depth || zeta.stencil_mask);
}

bool D3D12GSRender::can_publish_in_exact_batch(const watched_surface& record,
	const surface_writeback_plan& plan, exact_batch_scope scope)
{
	if (can_publish_exact_single_sample(record, plan))
		return true;
	if (scope == exact_batch_scope::single_sample || !d3d12::allow_shared_msaa() ||
		record.shared_writeback_pending || !plan.mask || !plan.range.rows.valid() ||
		!record.common || record.common->image() != record.resource.Get() || record.common->dirty() ||
		record.common->is_depth_surface() != record.is_depth ||
		record.common->base_addr != record.address || record.common->get_rsx_pitch() != record.pitch ||
		plan.range.address != record.address || plan.range.rows.pitch != record.pitch)
		return false;
	const auto desc = record.resource->GetDesc();
	const auto extent = d3d12::guest_size(record.resource.Get());
	const auto samples = desc.SampleDesc.Count;
	if ((samples != 2 && samples != 4) || record.common->get_spp() != samples ||
		record.common->requested_sample_pattern() != record.pattern ||
		!record.common->depth_pattern_matches(record.pattern) ||
		desc.Width != extent.width || desc.Height != extent.height ||
		desc.DepthOrArraySize != 1 || desc.MipLevels != 1)
		return false;

	if (!record.is_depth)
	{
		// The shared draw expands each native UNORM sample with
		// Texture2DMS.Load and packs it back into the same guest word.
		// Do not use this as evidence for a resolved or clipped copy.
		return (record.color == rsx::surface_color_format::a8r8g8b8 ||
				record.color == rsx::surface_color_format::a8b8g8r8) &&
			record.common->get_surface_color_format() == record.color &&
			desc.Format == get_color_surface_format(record.color) &&
			plan.exact_color && plan.mask.word == 4 && !plan.clipped_blit && !plan.extra_blit.rows.valid() &&
			!record.pending_blit && !record.merged_color_view && !record.blit_view_stale &&
			plan.range.rows.row_bytes == u64(extent.width) * 2 * 4 &&
			plan.range.rows.rows == u64(extent.height) * (samples / 2);
	}

	// Labels may retain a native DSV only through this MSAA
	// scope's stencil path. Never infer depth view identity from
	// quantized values or replace the bound image here.
	if (scope == exact_batch_scope::label_msaa_stencil &&
		(record.pending_z24s8.depth || !record.pending_z24s8.stencil_mask))
		return false;

	// Compare expanded guest Z16 words, integer stencil or the
	// raw D32 representation. MSAA D24 UNORM depth stays out.
	if (plan.exact_z16)
	{
		if (record.depth == rsx::surface_depth_format2::z16_float)
			return desc.Format == DXGI_FORMAT_R32_TYPELESS;
		return record.depth == rsx::surface_depth_format2::z16_uint && desc.Format == DXGI_FORMAT_R16_TYPELESS;
	}
	if (!plan.exact_z24s8)
		return false;
	const bool stencil_only = !record.pending_z24s8.depth && record.pending_z24s8.stencil_mask;
	if (record.depth == rsx::surface_depth_format2::z24s8_float)
		return desc.Format == DXGI_FORMAT_R32G8X24_TYPELESS && (stencil_only || plan.exact_z24f_depth);
	return record.depth == rsx::surface_depth_format2::z24s8_uint && desc.Format == DXGI_FORMAT_R24G8_TYPELESS && stencil_only;
}

bool D3D12GSRender::can_compare_exact_writebacks(const watched_surface& first, const surface_writeback_plan& a,
	const watched_surface& second, const surface_writeback_plan& b, exact_batch_scope scope)
{
	return can_publish_in_exact_batch(first, a, scope) && can_publish_in_exact_batch(second, b, scope);
}

void D3D12GSRender::preflight_surface_retirement(std::span<const std::pair<u64, u32>> retiring,
	bool compare_staged_bits, exact_batch_scope scope) const
{
    d3d12::profile::scope preflight(d3d12::profile::coherence_preflight);
	// Rebind or resolution change must not choose a guest value by
	// hash-map traversal. Prove the full retirement batch before any
	// readback or publication, including dirty owners that will remain.
	if (retiring.empty())
		return;
	std::vector<std::pair<u64, surface_writeback_plan>> dirty;
	for (const auto& [key, record] : m_watched_surfaces)
		if (record.needs_writeback() || record.shared_writeback_pending)
			dirty.emplace_back(key, describe_surface_writeback(record));
	for (const auto& [key, address] : retiring)
	{
		const auto& record = m_watched_surfaces.at(key);
		ensure(record.address == address);
		if (record.shared_writeback_pending)
			fmt::throw_exception("D3D12 cannot publish an unresolved shared draw");
		if (!record.needs_writeback())
			continue;
		const auto old = std::find_if(dirty.begin(), dirty.end(),
			[key](const auto& entry) { return entry.first == key; });
		ensure(old != dirty.end() && old->second.range.rows.valid());
		// A stale view is not a read source, but can still own exact
		// pending bits. The retirement path must not repack any other
		// native aspect or channel into RAM from that stale image.
		if (record.blit_view_stale && !old->second.exact_color && !old->second.clipped_blit &&
			!can_publish_in_exact_batch(record, old->second, scope))
			fmt::throw_exception("D3D12 cannot publish unproven writes from a stale blit view");
		for (const auto& [other_key, other] : dirty)
		{
			if (key == other_key) continue;
			if (!old->second.conflicts(other))
				continue;
			const auto& other_record = m_watched_surfaces.at(other_key);
			if (compare_staged_bits && can_compare_exact_writebacks(record, old->second, other_record, other, scope) &&
				std::any_of(retiring.begin(), retiring.end(), [other_key](const auto& entry)
					{ return entry.first == other_key; }))
				continue; // The staged batch will compare before publishing.
			fmt::throw_exception("D3D12 has competing pending guest writes at 0x%x and 0x%x",
				address, other_record.address);
		}
	}
}

void D3D12GSRender::finish_guest_writeback(watched_surface& record, u32 rows, u64 downloaded, u64 copied)
{
	d3d12::runtime::surface_readback_bytes += downloaded;
	rsx::frame_profile::count(rsx::frame_profile::metric::d3d12_surface_writeback_bytes, copied);
	invalidate_context_textures(record.address, ::narrow<u32>(u64(record.pitch) * rows));
	record.mark_guest_current();
}

void D3D12GSRender::publish_deferred_page(const d3d12::deferred_blit_page& page,std::span<const std::byte> data)
{
    const vm::mapped_range_pin pin(page.address,page.length,true);u64 revision=0;
    if(!pin)
        fmt::throw_exception("D3D12 deferred blit publication pin unavailable at 0x%x length=%u readable=%u writable=%u readers=0x%llx writers=0x%llx",
            page.address,page.length,vm::check_addr(page.address,vm::page_readable,page.length),vm::check_addr(page.address,vm::page_writable,page.length),
            vm::g_range_lock_bits[0].load(),vm::g_range_lock_bits[1].load());
    if(!pin.read_private_video_backing_revisions(page.address,page.length,std::span<u64>(&revision,1)))
        fmt::throw_exception("D3D12 deferred blit backing is no longer private at 0x%x",page.address);
    if(revision!=page.revision)
        fmt::throw_exception("D3D12 deferred blit backing revision changed at 0x%x expected=%llu actual=%llu",page.address,page.revision,revision);
    if(!pin.prepare_host_write(page.address,page.length))
        fmt::throw_exception("D3D12 deferred blit host write could not be prepared at 0x%x length=%u",page.address,page.length);
    std::memcpy(vm::get_super_ptr<std::byte>(page.address),data.data(),data.size());
}
void D3D12GSRender::flush_deferred_blits()
{
    m_deferred_blits.materialize_all([&](const auto& page,auto data){publish_deferred_page(page,data);});
}

void D3D12GSRender::synchronize_surface_memory(u32 address, u32 length, bool write, u64 only_key, bool queued_cpu)
{
    d3d12::profile::scope profiling(d3d12::profile::coherence);
	ensure(m_ctx->rsxthr->is_current_thread() || m_ctx->rsxthr->is_stopped());
    m_deferred_blits.materialize(address,length,[&](const auto& page,auto data){publish_deferred_page(page,data);});
	const auto keys = only_key ? std::vector<u64>{only_key} : m_guest_pages.surface_hits(address, length);
	const auto is_tiled = [&](u64 key) { return is_tiled_attachment_key(key); };
	if (std::any_of(keys.begin(), keys.end(), is_tiled))
	{
		if (!std::all_of(keys.begin(), keys.end(), is_tiled) || !flush_and_retire_tiled_attachment())
			fmt::throw_exception("D3D12 could not synchronize the exclusive tiled attachments");
		return;
	}
	std::vector<u64> stale_after_writeback;
	if (!only_key && !keys.empty())
	{
		// Page protection can report several GPU owners for one
		// request. Do not publish the first until we know the rest
		// cannot overwrite its pending guest bits.
		std::vector<std::pair<u64, u32>> publish;
		std::vector<surface_writeback_plan> writes;
		for (const auto key : keys)
		{
			const auto found = m_watched_surfaces.find(key);
			if (found == m_watched_surfaces.end()) continue;
			const auto& record = found->second;
			if (record.needs_writeback() || record.shared_writeback_pending)
			{
				publish.emplace_back(key, record.address);
				if (write)
					writes.push_back(describe_surface_writeback(record));
			}
		}
		const bool exact_batch = (write || queued_cpu) && can_stage_exact_surface_batch(publish, exact_batch_scope::retire_or_cpu);
		std::vector<watched_surface*> reload;
		if (!exact_batch)
			preflight_surface_retirement(publish);
		if (!write && queued_cpu && !publish.empty())
		{
			// Unlike renderer-local reads, a queued CPU request
			// can retire an unbound image after materialization.
			// A writer may itself be made stale by another writer.
			std::vector<std::pair<u64, surface_writeback_plan>> pending;
			for (const auto& [key, _] : publish)
				pending.emplace_back(key, describe_surface_writeback(m_watched_surfaces.at(key)));
			std::shared_lock lock(m_context_cache_mutex);
			for (auto& [key, other] : m_watched_surfaces)
			{
				auto* image = other.resource.Get();
				const auto extent = d3d12::guest_size(image);
				const auto rows = d3d12::guest_surface_rows(extent.width, extent.height, image->GetDesc().SampleDesc.Count,
					other.pitch, other.color, other.depth, other.is_depth);
				const auto all_bits = d3d12::guest_lane_authority(1, 1);
				if (std::none_of(pending.begin(), pending.end(), [&](const auto& source)
					{ return source.first != key && source.second.conflicts({rows, other.address, 0}, all_bits); }))
					continue;
				const auto owner = m_context_caches.find(other.owner);
				bool bound = false;
				if (owner != m_context_caches.end())
				{
					const auto& surfaces = owner->second->surfaces;
					bound = surfaces.m_bound_depth_stencil.second == image ||
						std::any_of(surfaces.m_bound_render_targets.begin(), surfaces.m_bound_render_targets.end(),
							[image](const auto& target) { return target.second == image; });
				}
				if (bound)
				{
					if (other.owner != m_ctx || other.needs_writeback() || other.shared_writeback_pending)
						fmt::throw_exception("D3D12 queued CPU read would stale a bound or unsynchronized surface");
					reload.push_back(&other);
					continue;
				}
				if (other.shared_writeback_pending ||
					(other.needs_writeback() && std::find(keys.begin(), keys.end(), key) == keys.end()))
					fmt::throw_exception("D3D12 queued CPU read would stale an unsynchronized surface");
				stale_after_writeback.push_back(key);
			}
		}
		if (write && !writes.empty())
		{
			// The CPU operation already invalidates the page hits.
			// Their GPU publication can reach beyond the requested
			// pages; don't leave an overlapping view there stale.
			auto stale = collect_stale_shared_views(keys, writes);
			if (!stale)
				fmt::throw_exception("D3D12 guest writeback overlaps a live or dirty surface outside the CPU write range");
			stale_after_writeback = std::move(*stale);
		}
		if (!reload.empty())
		{
			// This path applies only to CPU reads, which cannot leave a
			// clean bound alias showing old guest bytes. Keep the native
			// image identity and reserve every upload before publication.
			if (!std::all_of(publish.begin(), publish.end(), [&](const auto& entry)
				{
					const auto& producer = m_watched_surfaces.at(entry.first);
					return can_publish_exact_single_sample(producer, describe_surface_writeback(producer));
				}))
				fmt::throw_exception("D3D12 queued CPU read needs a single-sample batch for a bound attachment reload");

			std::vector<prepared_bound_alias_reload> prepared;
			prepared.reserve(reload.size());
			UINT64 budget = 128ull * 1024 * 1024;
			const watched_surface* full_float_zeta = nullptr;
			for (const auto* target : reload)
			{
				bool reload_float_depth = false;
				if (target->is_depth && target->depth == rsx::surface_depth_format2::z24s8_float)
				{
					const d3d12::guest_draw_rows view{watched_grid(*target), target->address, 0};
					const auto depth_bits = d3d12::guest_lane_authority(7, 4);
					reload_float_depth = std::any_of(publish.begin(), publish.end(), [&](const auto& entry)
					{
						return describe_surface_writeback(m_watched_surfaces.at(entry.first)).conflicts(view, depth_bits);
					});
					if (reload_float_depth)
					{
						ensure(!full_float_zeta); // at most one local DSV
						full_float_zeta = target;
					}
				}
				auto entry = reserve_bound_alias_reload(*target, budget, reload_float_depth);
				if (!entry)
					fmt::throw_exception("D3D12 queued CPU read cannot reserve its bound attachment reload");
				prepared.push_back(std::move(entry));
			}
			try
			{
				require_exact_surface_batch(publish, stale_after_writeback, "queued CPU read",
					exact_batch_scope::single_sample, reload, full_float_zeta, float_zeta_reload_scope::queued_cpu_baseline);
				retire_stale_shared_views(stale_after_writeback);
				stale_after_writeback.clear();
				for (usz i = 0; i < reload.size(); ++i)
					reload_bound_alias_view(*reload[i], prepared[i]);
			}
			catch (...)
			{
				// Commit marks the aliases stale before the first guest
				// write. If a later recording fails, force a full rebind.
				if (std::any_of(reload.begin(), reload.end(),
					[](const watched_surface* target) { return target->blit_view_stale; }))
				{
					m_targets_dirty = true;
					m_ctx->graphics_state |= rsx::pipeline_state::rtt_config_dirty |
						rsx::pipeline_state::fragment_program_state_dirty | rsx::pipeline_state::vertex_program_state_dirty;
				}
				throw;
			}
		}
		else if (exact_batch)
		{
			// Surviving views were checked above. Materialize all dirty
			// contributions before the write fault can drop its watches
			// or the read can expose a value. No ordered fallback.
			require_exact_surface_batch(publish, stale_after_writeback, "CPU access", exact_batch_scope::retire_or_cpu);
		}
	}
	for (const u64 key : keys)
	{
		auto found = m_watched_surfaces.find(key);
		if (found == m_watched_surfaces.end()) continue;
		auto& record = found->second;
		if (record.shared_writeback_pending)
			fmt::throw_exception("D3D12 unresolved shared draw writeback cannot be published by one attachment");
        // Only conversions of this GPU surface can change. CPU writes to
        // unrelated textures/guest RAM must not discard all live conversions.
        // Keep immutable allocations available for regeneration after a hit.
        if (write)
        {
            m_feedback_snapshots.invalidate(record.resource.Get());
            m_depth_aliases.invalidate(record.resource.Get());
            m_half_aliases.invalidate(record.resource.Get());
            m_volume_aliases.invalidate(record.resource.Get());
        }
		const auto desc = record.resource->GetDesc();
		const u32 rows = record.common ? record.common->guest_rows() :
			d3d12::guest_size(record.resource.Get()).height * (desc.SampleDesc.Count > 1 ? desc.SampleDesc.Count / 2 : 1);
        if (record.needs_writeback() && !record.shared_writeback_pending)
        {
            const auto plan=describe_surface_writeback(record);
            if(can_publish_in_exact_batch(record,plan,exact_batch_scope::retire_or_cpu))
            {
                const std::pair<u64,u32> single{key,record.address};
                publish_exact_surface_batch(std::span(&single,1),{},true,{},nullptr,exact_batch_scope::retire_or_cpu);
            }
        }
		if (record.needs_writeback())
		{
            d3d12::profile::download(record.address,::narrow<u32>(u64(record.pitch)*rows),static_cast<unsigned>(desc.Format),::narrow<u32>(desc.Width),desc.Height,record.is_depth);
			bool bound = false;
			if (record.owner == m_ctx && m_ctx->resources)
			{
				bound = surface_cache().m_bound_depth_stencil.second == record.resource.Get();
				for (const auto& attachment : surface_cache().m_bound_render_targets)
					bound |= attachment.second == record.resource.Get();
			}
			const auto state = bound ? (record.is_depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET)
				: D3D12_RESOURCE_STATE_GENERIC_READ;
			u64 copied_bytes = 0, downloaded_bytes = 0;
			const auto rect = record.pending_blit;
			const auto guest = d3d12::guest_size(record.resource.Get());
			const auto samples = desc.SampleDesc.Count;
			const auto pending = describe_surface_writeback(record);
			const bool exact_z24s8 = pending.exact_z24s8;
			const bool raw_msaa_d32 = samples > 1 && pending.exact_z24f_depth;
			const auto& written = pending.range;
			if (pending.masked_msaa_z24)
			{
				const auto& common = record.common;
				// A known guest mask cannot make an unavailable host
				// plane readable. Validate its transition and view
				// before issuing commands, including scaled readback.
				if (!common || !common->metadata_valid() || !common->is_depth_surface() ||
					common->image() != record.resource.Get() ||
					common->base_addr != record.address || common->get_rsx_pitch() != record.pitch ||
					common->get_surface_depth_format() != record.depth || common->get_spp() != samples ||
					!common->depth_pattern_matches(record.pattern) ||
					d3d12::attachment_state(common->use()) != state ||
					desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.DepthOrArraySize != 1 ||
					desc.MipLevels != 1 || !(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ||
					(desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) ||
					desc.Width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION / 2 ||
					desc.Height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION / (samples / 2))
					fmt::throw_exception("D3D12 cannot publish the MSAA Z24S8 write mask without a matching sample grid");
				const auto depth_output = raw_msaa_d32 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R32_FLOAT;
				if ((record.pending_z24s8.depth &&
					 !d3d12::supports_msaa_zeta_expansion(m_device.Get(), desc.Format, 0, depth_output)) ||
					(record.pending_z24s8.stencil_mask &&
					 !d3d12::supports_msaa_zeta_expansion(m_device.Get(), desc.Format, 1, DXGI_FORMAT_R8_UINT)))
					fmt::throw_exception("D3D12 cannot publish a written MSAA Z24S8 plane without its sample view");
			}
			if (pending.clipped_blit)
			{
				const D3D12_BOX box{rect.x, rect.y, 0, rect.x + rect.width, rect.y + rect.height, 1};
				const auto bytes = rsx::download_blit_rectangle(record.resource.Get(), record.color,
					m_device.Get(), m_command_queue.Get(), m_readback_resources, get_current_resource_storage(), state, box);
				downloaded_bytes = bytes.size();
				copied_bytes = d3d12::commit_guest_grid(written.address, bytes, written.rows.pitch, written.rows.rows);
			}
			else if ((exact_z24s8 || pending.masked_msaa_z24) &&
				!record.pending_z24s8.depth && record.pending_z24s8.stencil_mask)
			{
				const auto grid = d3d12::guest_surface_rows(guest.width, guest.height, samples, record.pitch,
					record.color, record.depth, true);
				ensure(grid.valid() && grid.rows == rows);
				const auto bytes = rsx::download_stencil_surface(record.resource.Get(), m_device.Get(),
					m_command_queue.Get(), m_readback_resources, get_current_resource_storage(), state,
					record.pattern, &m_sample_pipeline_cache);
				downloaded_bytes = bytes.size();
				copied_bytes = d3d12::commit_guest_stencil_slice(record.address, bytes, grid,
					{grid, record.address, 0}, record.pending_z24s8.stencil_mask);
			}
			else if (((exact_z24s8 && samples == 1) || pending.masked_msaa_z24) &&
				record.pending_z24s8.depth && !record.pending_z24s8.stencil_mask)
			{
				const auto planes = rsx::download_depth_surface(record.resource.Get(), record.depth, m_device.Get(),
					m_command_queue.Get(), m_readback_resources, get_current_resource_storage(), state,
					record.pattern, &m_sample_pipeline_cache, false, raw_msaa_d32);
				ensure(written.rows.valid() && written.rows.rows == rows &&
					planes[0].size() == written.rows.packed_bytes() && planes[1].empty());
				downloaded_bytes = planes[0].size();
				copied_bytes = d3d12::commit_guest_z24s8_grid(record.address, planes[0], record.pitch, rows, record.pending_z24s8);
			}
			else if (!writeback_color_through_dma(record, state, copied_bytes))
			{
				const auto bytes = d3d12::common_surface_traits::pack_bound_guest_grid(get_current_resource_storage(),
					m_device.Get(), m_command_queue.Get(), m_readback_resources, record.resource.Get(), state,
					record.pattern, &m_sample_pipeline_cache, record.color, record.depth, record.is_depth, raw_msaa_d32);
				downloaded_bytes = bytes.size();
				if (exact_z24s8 || pending.masked_msaa_z24)
					copied_bytes = d3d12::commit_guest_z24s8_grid(record.address, bytes, record.pitch, rows, record.pending_z24s8);
				else if (!record.is_depth)
				{
					// Combine pre-existing channel authority with the
					// blit's *additional* rectangle. Exclude the rect from
					// the broad merge so each guest byte is published once.
					if (record.pending_blit)
					{
						const auto grid = d3d12::guest_surface_rows(guest.width, guest.height, samples,
							record.pitch, record.color, record.depth, false);
						const auto word = rsx::get_format_block_size_in_bytes(record.color);
						ensure(samples == 1 && desc.Width == guest.width && desc.Height == guest.height &&
							d3d12::exact_guest_color_authority(record.color, record.resource.Get(), record.pending_color).valid());
						copied_bytes = d3d12::commit_guest_blit_rect(record.address, bytes, grid, record.pending_blit, word);
						if (record.pending_color)
							copied_bytes += d3d12::commit_guest_color_grid(record.address, bytes, record.pitch, rows,
								record.color, record.resource.Get(), record.pending_color, record.pending_blit);
					}
					else
						copied_bytes = d3d12::commit_guest_color_grid(record.address, bytes, record.pitch, rows,
							record.color, record.resource.Get(), record.pending_color);
				}
				else
					copied_bytes = d3d12::commit_guest_grid(record.address, bytes, record.pitch, rows);
			}
			else
				downloaded_bytes = copied_bytes;
			finish_guest_writeback(record, rows, downloaded_bytes, copied_bytes);
		}
		if (write)
		{
			invalidate_watched_attachment(record);
			remove_watched_surface(key);
		}
		else m_guest_pages.set(key, record.address, u64(record.pitch) * rows, d3d12::guest_protection::readonly, true);
	}
	retire_stale_shared_views(stale_after_writeback);
	// Invalidate even when no render target overlaps: guest writes can target
	// texture-only ranges. Keep renderer-local and queued CPU access identical.
	if (write) invalidate_context_textures(address, length);
}

void D3D12GSRender::retire_context_surfaces(const rsx::context* owner)
{
	for (const u64 key : m_tiled_attachment_keys)
	{
		const auto found = m_watched_surfaces.find(key);
		if (key && found != m_watched_surfaces.end() && found->second.owner == owner)
		{
			if (!flush_and_retire_tiled_attachment())
				fmt::throw_exception("D3D12 context retirement could not write back the tiled attachments");
			break;
		}
	}
	std::vector<std::pair<u64, u32>> owned;
	std::vector<std::pair<u64, u32>> pending;
	std::vector<u64> retiring_keys;
	std::vector<surface_writeback_plan> writes;
	for (const auto& [key, record] : m_watched_surfaces)
	{
		if (record.owner != owner)
			continue;
		owned.emplace_back(key, record.address);
		retiring_keys.push_back(key);
		if (record.needs_writeback() || record.shared_writeback_pending)
		{
			pending.emplace_back(key, record.address);
			writes.push_back(describe_surface_writeback(record));
		}
	}

	// This is a context batch, not a page fault: only release the
	// retiring context's watches. Check other owners before the first
	// commit; only discard a retained alias if RAM will be authoritative.
	const bool exact_batch = can_stage_exact_surface_batch(pending, exact_batch_scope::retire_or_cpu);
	if (!exact_batch)
		preflight_surface_retirement(owned);
	auto stale = collect_stale_shared_views(retiring_keys, writes);
	if (!stale)
		fmt::throw_exception("D3D12 context retirement would stale a live or dirty surface");
	if (exact_batch)
		require_exact_surface_batch(pending, *stale, "context retirement", exact_batch_scope::retire_or_cpu);
	for (const auto& [key, address] : owned)
		synchronize_surface_memory(address, 1, true, key);
	retire_stale_shared_views(*stale);
}

void D3D12GSRender::synchronize_surface_reads(u32 address, u32 length)
{
	if (!m_has_detached_dirty_surfaces || m_watched_surfaces.empty() || !length)
		return;
	// Page hits include disjoint owners on the same protected page.
	// Preflight the whole interval before publishing the first owner.
	// This is a renderer-local read: a pending draw may still use
	// bindings selected before this upload, so do not retire them here.
	synchronize_surface_memory(address, length, false);
}

void D3D12GSRender::reset_timer()
{
	m_timers.draw_calls_count = 0;
	m_timers.draw_calls_duration = 0;
	m_timers.prepare_rtt_duration = 0;
	m_timers.vertex_index_duration = 0;
	m_timers.vertex_upload_duration = 0;
	m_timers.texture_upload_duration = 0;
	m_timers.texture_upload_bytes = 0;
	m_timers.buffer_upload_size = 0;
	m_timers.program_load_duration = 0;
	m_timers.constants_duration = 0;
	m_timers.texture_duration = 0;
	m_timers.flip_duration = 0;
}

resource_storage& D3D12GSRender::get_current_resource_storage()
{
return m_per_frame_storage[m_frame_index];
}

resource_storage& D3D12GSRender::get_non_current_resource_storage()
{
return m_per_frame_storage[1 - m_frame_index];
}
#endif

