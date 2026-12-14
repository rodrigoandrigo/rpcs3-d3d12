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
#include "D3D12GSRender.h"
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
	while (fence->GetCompletedValue() < 1)
	{
		if (WaitForSingleObjectEx(event.handle, 1000, FALSE) == WAIT_FAILED)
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
	result |= m_texture_cache.invalidate_address(addr);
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
	m_texture_cache.pages = &m_guest_pages;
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
    for(auto& storage:m_per_frame_storage)storage.on_submitted=[this](auto queue,auto lists,UINT count){m_query_pool.submitted(queue,lists,count);};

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
    m_direct_vertex_upload=SUCCEEDED(m_device->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE,&architecture,sizeof(architecture)))&&architecture.UMA;
    if(const char* root=std::getenv("RPCS3_XBOX_TEST_ROOT"))
    {
        if(fs::is_file(std::string(root)+"/vertex-direct"))m_direct_vertex_upload=true;
        if(fs::is_file(std::string(root)+"/vertex-copy"))m_direct_vertex_upload=false;
    }
    rsx_log.notice("D3D12 dynamic vertex policy: direct=%u UMA=%u coherent=%u",m_direct_vertex_upload,architecture.UMA,architecture.CacheCoherentUMA);
	m_rtts.init(m_device.Get());
	m_readback_resources.init(m_device.Get(), 1024 * 1024 * 128, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
	m_buffer_data.init(m_device.Get(), 1024 * 1024 * 16, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
	m_buffer_data.set_retainer([this](ComPtr<ID3D12Resource> old) {
		get_current_resource_storage().dirty_textures.push_back(std::move(old));
	});

	CHECK_HRESULT(
		m_device->CreateCommittedResource(
			d3d12::address_of(CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT)),
			D3D12_HEAP_FLAG_NONE,
			d3d12::address_of(CD3DX12_RESOURCE_DESC::Buffer(1024 * 1024 * 16)),
			D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
			nullptr,
			IID_PPV_ARGS(m_vertex_buffer_data.GetAddressOf())
			)
		);

	// The embedded frontend owns overlays. Do not initialize the retired D2D UI.
    d3d12::presentation().attach(m_device.Get(),m_command_queue.Get());
}

D3D12GSRender::~D3D12GSRender()
{
    d3d12::diagnostics::unbind_device(m_device.Get());
    try {d3d12::finish_uwp_frames(m_device.Get(), m_command_queue.Get());} catch (...) {}
	if (!m_device)
	{
		//Initialization must have failed
		return;
	}

	wait_for_command_queue(m_device.Get(), m_command_queue.Get());

	// Stop the transplanted subsystems with the device still alive: persist
	// queued manifest records and the serialized pipeline library, then wind
	// down their threads before the device reference is released below.
	d3d12::pso::flush();
	d3d12::pso::shutdown();
	d3d12::shader_cache::shutdown();
	d3d12::diagnostics::reset();

	m_texture_cache.unprotect_all();
	m_guest_pages.clear();

	m_dummy_texture->Release();
	m_per_frame_storage[0].release();
	m_per_frame_storage[1].release();
	m_output_scaling_pass.release();

	g_d3d12_device = nullptr;
	d3d12::presentation().detach();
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
    d3d12::finish_uwp_frames(m_device.Get(), m_command_queue.Get());
    if (auto frame = d3d12::drain_uwp_frames(); frame && m_frame && m_frame->can_consume_frame())
        m_frame->present_frame(std::move(frame->pixels), frame->width * 4, frame->width, frame->height, true);
	m_cpu_access_queue.close();
	m_guest_pages.clear();
	d3d12::presentation().clear_frame();
    m_performance_policy.reset();
}

bool D3D12GSRender::on_local_task(rsx::FIFO::state)
{
	process_surface_requests();
	apply_surface_invalidations();
	return true;
}

// clear_surface is now dispatched through the current RSX virtual hook.
// Semaphore/writeback integration must use the current framebuffer barriers;
// the removed do_method hook was never invoked by this version of RSX.

bool D3D12GSRender::end_draw()
{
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
	storage.close("capacity_reclaim");
	storage.execute(m_command_queue.Get());
	wait_for_command_queue(m_device.Get(), m_command_queue.Get());
	storage.reset();
	storage.dirty_textures.clear();
	storage.temporary_passes.clear();
	storage.retired_descriptor_heaps.clear();
	storage.recorded_objects.clear_completed();
	storage.ram_framebuffer.Reset();
	m_buffer_data.reset_completed();
	m_readback_resources.reset_completed();
	m_ctx->graphics_state |= rsx::pipeline_state::rtt_config_dirty;
	d3d12::set_sample_positions(m_device.Get(), storage.command_list.Get(), m_active_sample_pattern);
}

void D3D12GSRender::emit_draw()
{
    d3d12::profile::scope profiling(d3d12::profile::draw);
    d3d12::runtime::operation drawing(d3d12::runtime::stage::draw);
    CHECK_HRESULT(m_device->GetDeviceRemovedReason());
    d3d12::runtime::last_operation="prepare_render_targets";
	// Recorded objects own pending GPU uses independently of cache membership.
	m_texture_cache.trim_to_budget();
	reclaim_batch_capacity();
    get_current_resource_storage().pending_gpu_work = true;
	std::chrono::time_point<steady_clock> start_duration = steady_clock::now();
	prepare_render_targets(get_current_resource_storage().command_list.Get());
	if (!m_ctx->graphics_state.test(rsx::pipeline_state::rtt_config_valid)) return;

    d3d12::runtime::last_operation="load_program";
	std::chrono::time_point<steady_clock> program_load_start = steady_clock::now();
	load_program();
	std::chrono::time_point<steady_clock> program_load_end = steady_clock::now();
	m_timers.program_load_duration += std::chrono::duration_cast<std::chrono::microseconds>(program_load_end - program_load_start).count();

	if (!m_ctx->program.fragment_program.valid)
	{
		return;
	}
    prepare_motion_shader(m_current_vertex_shader,true);
    prepare_motion_shader(m_current_fragment_shader,false);

	std::chrono::time_point<steady_clock> rtt_duration_start = steady_clock::now();
	prepare_render_targets(get_current_resource_storage().command_list.Get());

	std::chrono::time_point<steady_clock> rtt_duration_end = steady_clock::now();
	m_timers.prepare_rtt_duration += std::chrono::duration_cast<std::chrono::microseconds>(rtt_duration_end - rtt_duration_start).count();

	std::chrono::time_point<steady_clock> vertex_index_duration_start = steady_clock::now();
	const size_t texture_count = std::get<2>(m_current_pso);
	// A 2D attachment cannot be exposed as a 1D/3D/cube SRV. Materialize
	// overlapping GPU writes before taking any per-draw upload/descriptor
	// offsets: synchronous readback may retire and reset the command list.
	const auto synchronize_non2d_alias = [&](const auto& texture)
	{
		if (!texture.enabled() || !texture.width() || !texture.height() ||
			texture.get_extended_texture_dimension() == rsx::texture_dimension_extended::texture_dimension_2d) return;
		const u32 address = rsx::get_address(m_ctx, texture.offset(), texture.location());
        if(texture.get_extended_texture_dimension()==rsx::texture_dimension_extended::texture_dimension_3d &&
            texture.border_type() && (texture.format()&CELL_GCM_TEXTURE_LN) && (texture.format()&~(CELL_GCM_TEXTURE_LN|CELL_GCM_TEXTURE_UN))==CELL_GCM_TEXTURE_A8R8G8B8 &&
            texture.get_exact_mipmap_count()==1 && volume_alias_source(address,texture.width(),texture.height(),texture.depth(),texture.pitch())) return;
		if (m_rtts.get_texture_from_render_target_if_applicable(address) ||
			m_rtts.get_texture_from_depth_stencil_if_applicable(address))
        {
            d3d12::profile::alias(address,texture.format()&~(CELL_GCM_TEXTURE_LN|CELL_GCM_TEXTURE_UN),static_cast<unsigned>(texture.get_extended_texture_dimension()),texture.width(),texture.height(),texture.get_exact_mipmap_count(),!(texture.format()&CELL_GCM_TEXTURE_LN));
			synchronize_surface_memory(address, get_texture_size(texture), false);
        }
	};
	for (size_t i = 0; i < texture_count; ++i)
		if (m_ctx->program.fp_metadata.referenced_textures_mask & (1u << i))
			synchronize_non2d_alias(m_ctx->register_state->fragment_textures[i]);
	if (m_ctx->program.vp_metadata.referenced_textures_mask)
		for (u32 i=0; i<4; ++i)
			if (m_ctx->program.vp_metadata.referenced_textures_mask & (1u << i))
				synchronize_non2d_alias(m_ctx->register_state->vertex_textures[i]);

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


	UINT vertex_buffer_count = static_cast<UINT>(vertex_buffer_views.size());
	if (m_scene_capture.active() && m_scene_start_time == 0)
    {
		m_scene_start_time = std::chrono::duration<double>(steady_clock::now().time_since_epoch()).count();
        m_scene_submission_epoch=m_submission_epoch;
    }
	m_scene_capture.begin_draw();
	m_pending_motion_constants.reset();
    m_pending_jitter_bank={};
	upload_textures(get_current_resource_storage().command_list.Get(), 16);
	upload_vertex_textures(get_current_resource_storage().command_list.Get());
	m_timers.texture_upload_duration += std::chrono::duration_cast<std::chrono::microseconds>(steady_clock::now() - vertex_upload_end).count();

    capture_temporal_boundary(indexed_draw);

	std::chrono::time_point<steady_clock> vertex_index_duration_end = steady_clock::now();
	m_timers.vertex_index_duration += std::chrono::duration_cast<std::chrono::microseconds>(vertex_index_duration_end - vertex_index_duration_start).count();


    const auto fragment_constant_view=upload_fragment_shader_constants();
    upload_and_bind_scale_offset_matrix(currentDescriptorIndex+vertex_buffer_views.size());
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
		m_device->CreateShaderResourceView(m_vertex_buffer_data.Get(), &view,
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
	{ // All 16 entries declared by the shared root signature are initialized.

		m_device->CopyDescriptorsSimple(16,
			CD3DX12_CPU_DESCRIPTOR_HANDLE(get_current_resource_storage().descriptors_heap->GetCPUDescriptorHandleForHeapStart())
				.Offset((UINT)get_current_resource_storage().descriptors_heap_index, m_descriptor_stride_srv_cbv_uav),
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
			.Offset((INT)get_current_resource_storage().descriptors_heap_index, m_descriptor_stride_srv_cbv_uav)
			);
		bind_table(SAMPLERS_SLOT,
			CD3DX12_GPU_DESCRIPTOR_HANDLE(get_current_resource_storage().sampler_descriptor_heap[get_current_resource_storage().sampler_descriptors_heap_index]->GetGPUDescriptorHandleForHeapStart())
			.Offset((INT)sampler_bank.offset, m_descriptor_stride_samplers)
			);

		get_current_resource_storage().descriptors_heap_index += 16;
	}

	{ // Bind all four vertex slots, including legal null descriptors.
		auto& storage = get_current_resource_storage();
		m_device->CopyDescriptorsSimple(4,
			CD3DX12_CPU_DESCRIPTOR_HANDLE(storage.descriptors_heap->GetCPUDescriptorHandleForHeapStart(),
				static_cast<INT>(storage.descriptors_heap_index), m_descriptor_stride_srv_cbv_uav),
			m_current_vertex_texture_descriptors->GetCPUDescriptorHandleForHeapStart(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		if(sampler_bank.copy)m_device->CopyDescriptorsSimple(4,
			CD3DX12_CPU_DESCRIPTOR_HANDLE(storage.sampler_descriptor_heap[storage.sampler_descriptors_heap_index]->GetCPUDescriptorHandleForHeapStart(),
				static_cast<INT>(sampler_bank.offset+16), m_descriptor_stride_samplers),
			m_current_vertex_sampler_descriptors->GetCPUDescriptorHandleForHeapStart(), D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
		bind_table(VERTEX_TEXTURES_SLOT,
			CD3DX12_GPU_DESCRIPTOR_HANDLE(storage.descriptors_heap->GetGPUDescriptorHandleForHeapStart(),
				static_cast<INT>(storage.descriptors_heap_index), m_descriptor_stride_srv_cbv_uav));
		bind_table(VERTEX_SAMPLERS_SLOT,
			CD3DX12_GPU_DESCRIPTOR_HANDLE(storage.sampler_descriptor_heap[storage.sampler_descriptors_heap_index]->GetGPUDescriptorHandleForHeapStart(),
				static_cast<INT>(sampler_bank.offset+16), m_descriptor_stride_samplers));
		storage.descriptors_heap_index += 4;
        if(sampler_bank.copy)
        {
            storage.current_sampler_index+=20;
            d3d12::commit_sampler_bank(storage.sampler_descriptor_heap[storage.sampler_descriptors_heap_index].Get(),sampler_bank.offset);
        }
        storage.trace.note(sampler_bank.copy?"SamplerBankCopy":"SamplerBankReuse",sampler_bank.offset,storage.current_sampler_index,d3d12::sampler_epoch());
	}

	std::chrono::time_point<steady_clock> texture_duration_end = steady_clock::now();
	m_timers.texture_duration += std::chrono::duration_cast<std::chrono::microseconds>(texture_duration_end - texture_duration_start).count();
    for(unsigned slot=0;slot<4;++slot)if(auto* target=m_rtts.m_bound_render_targets[slot].second)
    {const auto desc=target->GetDesc();storage.trace.note("RenderTarget",slot,static_cast<unsigned>(desc.Format),desc.Width,desc.Height);}
    if(auto* depth=m_rtts.m_bound_depth_stencil.second)
    {const auto desc=depth->GetDesc();storage.trace.note("DepthTarget",static_cast<unsigned>(desc.Format),desc.Width,desc.Height,desc.SampleDesc.Count);}
    storage.trace.note("OMSetRenderTargets",m_rtts.m_bound_render_targets_config.second,m_rtts.current_rtts_handle.ptr,m_rtts.m_bound_depth_stencil.second?m_rtts.current_ds_handle.ptr:0);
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
    storage.trace.note("RSSetScissorRects",scissor.left,scissor.top,scissor.right,scissor.bottom);
	get_current_resource_storage().command_list->RSSetScissorRects(1, &scissor);
	if (g_cfg.video.debug_output)
	{
		static u32 traced = 0;
		if (traced++ < 64) rsx_log.warning("D3D12 draw trace: vertices=%u indexed=%u clip=%ux%u scissor=%d,%d,%d,%d target=%x stride0=%x offset0=%x",
			static_cast<u32>(vertex_count), indexed_draw, clip_w, clip_h, scissor.left, scissor.top, scissor.right, scissor.bottom,
			m_rtts.m_bound_render_targets[0].first, m_vertex_layout_state[0], m_vertex_layout_state[1]);
	}

	get_current_resource_storage().command_list->IASetPrimitiveTopology(m_draw_topology);
    if(indexed_draw)
    {
        storage.trace.index(m_current_index_view.BufferLocation,m_current_index_view.SizeInBytes);
        storage.command_list->IASetIndexBuffer(&m_current_index_view);
    }


    if (m_scene_capture.active())
    {
        unsigned count = 0, slot = 0;
        for (unsigned i = 0; i < 4; ++i) if (m_rtts.m_bound_render_targets[i].second) { ++count; slot = i; }
        // The donor tracks one colour target per draw; do not silently infer
        // which MRT carries the scene. An incomplete frame is never selected.
        if (count > 1) m_scene_capture.invalidate();
        else if (count == 1)
        {
            unsigned mask = (m_ctx->register_state->color_mask_r(slot) ? 1 : 0) |
                (m_ctx->register_state->color_mask_g(slot) ? 2 : 0) |
                (m_ctx->register_state->color_mask_b(slot) ? 4 : 0) |
                (m_ctx->register_state->color_mask_a(slot) ? 8 : 0);
            m_scene_capture.commit(m_device.Get(),m_rtts.m_bound_render_targets[slot].second,
                m_rtts.m_bound_depth_stencil.second,m_ctx->register_state->depth_test_enabled(),
                m_ctx->register_state->depth_write_enabled(),
                (m_ctx->register_state->blend_enabled_mask() & (1u << slot)) != 0,mask);
            const bool motion_bound = record_motion_draw(slot,mask);
            if (m_object_motion_enabled && (mask & 7) && !motion_bound)
                m_incomplete_motion_targets.insert(m_rtts.m_bound_render_targets[slot].second);
        }
    }

    if(m_taa_enabled&&m_scene_capture.active())
    {
        if(m_jitter_draws.size()>=16384)m_jitter_overflow=true;
        else
        {
            d3d12::temporal::jitter_draw draw{};
            unsigned targets=0;
            for(unsigned slot=0;slot<4;++slot)if(auto* target=m_rtts.m_bound_render_targets[slot].second)
            {
                ++targets;draw.color=reinterpret_cast<std::uintptr_t>(target);
                draw.color_mask=(m_ctx->register_state->color_mask_r(slot)?1u:0u)|
                    (m_ctx->register_state->color_mask_g(slot)?2u:0u)|(m_ctx->register_state->color_mask_b(slot)?4u:0u)|
                    (m_ctx->register_state->color_mask_a(slot)?8u:0u);
            }
            if(targets>1)m_jitter_overflow=true;
            if(targets<=1&&!draw.color_mask)bind_depth_jitter_draw();
            draw.depth=reinterpret_cast<std::uintptr_t>(m_rtts.m_bound_depth_stencil.second);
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
    storage.trace.note("DrawPipeline",m_current_vertex_shader->id,m_current_fragment_shader->id,static_cast<unsigned>(m_draw_topology),vertex_count);
    storage.trace.draw(indexed_draw,static_cast<unsigned>(vertex_count),static_cast<unsigned>(storage.descriptors_heap_index),static_cast<unsigned>(storage.current_sampler_index));
	get_current_resource_storage().pending_gpu_work = true;
	if (indexed_draw)
	{
        // A cached feedback copy remains valid only while its source is unchanged.
        for(u32 slot=0;slot<4;++slot)if(m_ctx->register_state->color_mask_r(slot)||m_ctx->register_state->color_mask_g(slot)||m_ctx->register_state->color_mask_b(slot)||m_ctx->register_state->color_mask_a(slot))
            {m_feedback_snapshots.invalidate(m_rtts.m_bound_render_targets[slot].second); m_depth_aliases.invalidate(m_rtts.m_bound_render_targets[slot].second); m_half_aliases.invalidate(m_rtts.m_bound_render_targets[slot].second); m_volume_aliases.invalidate(m_rtts.m_bound_render_targets[slot].second);}
        if(d3d12::depth_may_write(m_ctx->register_state->depth_test_enabled(),m_ctx->register_state->depth_write_enabled(),m_ctx->register_state->stencil_test_enabled()))
            {m_feedback_snapshots.invalidate(m_rtts.m_bound_depth_stencil.second); m_depth_aliases.invalidate(m_rtts.m_bound_depth_stencil.second); m_half_aliases.invalidate(m_rtts.m_bound_depth_stencil.second); m_volume_aliases.invalidate(m_rtts.m_bound_depth_stencil.second);}
		watch_bound_surfaces();
		get_current_resource_storage().command_list->DrawIndexedInstanced((UINT)vertex_count, 1, 0, 0, 0);
	}
	else
	{
        // A cached feedback copy remains valid only while its source is unchanged.
        for(u32 slot=0;slot<4;++slot)if(m_ctx->register_state->color_mask_r(slot)||m_ctx->register_state->color_mask_g(slot)||m_ctx->register_state->color_mask_b(slot)||m_ctx->register_state->color_mask_a(slot))
            {m_feedback_snapshots.invalidate(m_rtts.m_bound_render_targets[slot].second); m_depth_aliases.invalidate(m_rtts.m_bound_render_targets[slot].second); m_half_aliases.invalidate(m_rtts.m_bound_render_targets[slot].second); m_volume_aliases.invalidate(m_rtts.m_bound_render_targets[slot].second);}
        if(d3d12::depth_may_write(m_ctx->register_state->depth_test_enabled(),m_ctx->register_state->depth_write_enabled(),m_ctx->register_state->stencil_test_enabled()))
            {m_feedback_snapshots.invalidate(m_rtts.m_bound_depth_stencil.second); m_depth_aliases.invalidate(m_rtts.m_bound_depth_stencil.second); m_half_aliases.invalidate(m_rtts.m_bound_depth_stencil.second); m_volume_aliases.invalidate(m_rtts.m_bound_depth_stencil.second);}
		watch_bound_surfaces();
		get_current_resource_storage().command_list->DrawInstanced((UINT)vertex_count, 1, 0, 0);
	}



    if(query_sample)m_query_pool.end(storage.command_list.Get(),query_sample);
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
    for(unsigned i=0;i<4;++i)if(m_rtts.m_bound_render_targets[i].second){slot=i;++count;}
    if(count!=1)return;
    const auto address=m_rtts.m_bound_render_targets[slot].first;
    auto* display=m_rtts.m_bound_render_targets[slot].second;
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
    if(!boundary.scene||!boundary.depth)return;
    const auto color=boundary.scene->GetDesc(),depth=boundary.depth->GetDesc();
    if(color.SampleDesc.Count!=1||depth.SampleDesc.Count!=1||color.Width!=depth.Width||color.Height!=depth.Height)return;
    const auto motion_field=m_frame_motion_targets.find(boundary.scene.Get());
    if(motion_field!=m_frame_motion_targets.end())boundary.motion_raw=motion_field->second->raw();
    boundary.depth_state=m_rtts.m_bound_depth_stencil.second==boundary.depth.Get()?D3D12_RESOURCE_STATE_DEPTH_WRITE:D3D12_RESOURCE_STATE_GENERIC_READ;
    // Prepare metadata allocation before changing command recording ownership.
    m_temporal_boundaries.reserve(m_temporal_boundaries.size()+1);
    auto& storage=get_current_resource_storage();const auto hr=storage.split_command_list(boundary.tag);CHECK_HRESULT(hr);
    if(hr!=S_OK)return;
    m_temporal_boundaries.push_back(std::move(boundary));
    if(indexed)storage.command_list->IASetIndexBuffer(&m_current_index_view);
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
    auto* scene = m_rtts.m_bound_render_targets[slot].second;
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
        D3D12_CPU_DESCRIPTOR_HANDLE targets[]{m_rtts.current_rtts_handle,field->second->raw_rtv()};
        D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{m_buffer_data.get_heap()->GetGPUVirtualAddress()+offset,sizeof(constants)};
        m_device->CreateConstantBufferView(&cbv,CD3DX12_CPU_DESCRIPTOR_HANDLE(storage.descriptors_heap->GetCPUDescriptorHandleForHeapStart()).Offset(m_current_transform_constants_buffer_descriptor_id,m_descriptor_stride_srv_cbv_uav));
        storage.command_list->SetPipelineState(found->second.second.Get());
        const auto* depth=m_rtts.m_bound_depth_stencil.second?&m_rtts.current_ds_handle:nullptr;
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
        !m_rtts.m_bound_depth_stencil.second||m_rtts.m_bound_depth_stencil.second->GetDesc().SampleDesc.Count!=1)return false;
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
        m_rtts.m_bound_render_targets[slot].first,m_rtts.m_bound_depth_stencil.first,blended?1u:0u};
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
    if (info.skip_frame)
    {
        if(m_scene_start_time>0||get_current_resource_storage().segments.pending())m_temporal_prefix_tainted=true;
        finish_scene_capture(nullptr,0,0);return false;
    }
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
    }

    ID3D12Resource* source = m_rtts.get_texture_from_render_target_if_applicable(address);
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
    dump_diagnostic_targets();
    finish_scene_capture(source,static_cast<u32>(display.width),static_cast<u32>(display.height));
    auto& storage = get_current_resource_storage();
    auto* commands = storage.command_list.Get();
    bool bound = false;
    for (const auto& target : m_rtts.m_bound_render_targets)
        bound |= target.second && target.second == source;
    bool ram_source = false;
    if (!source && display.width && display.height)
    {
        const usz row_bytes = static_cast<usz>(display.width) * 4;
        ensure(display.pitch >= row_bytes);
        ensure(vm::check_addr(address, vm::page_readable,
            ::narrow<u32>(static_cast<usz>(display.pitch) * display.height)));
        const usz pitch = utils::align(row_bytes, 256u);
        const usz bytes = pitch * display.height;
        const usz offset = m_buffer_data.alloc<512>(bytes);
        auto* mapped = m_buffer_data.map<std::byte>(offset);
        for (u32 row = 0; row < display.height; ++row)
            std::memcpy(mapped + row * pitch, static_cast<const std::byte*>(vm::base(address)) + row * display.pitch, row_bytes);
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
    CHECK_HRESULT(m_command_queue->Signal(storage.frame_finished_fence.Get(), storage.fence_value));
    CHECK_HRESULT(storage.frame_finished_fence->SetEventOnCompletion(storage.fence_value++, storage.frame_finished_handle));
    storage.in_use = true;
    storage.dirty_textures.splice(storage.dirty_textures.end(), m_rtts.invalidated_resources);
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
	{
		std::lock_guard lock(m_surface_invalidation_mutex);
		ranges.swap(m_surface_invalidations);
	}
	for (const auto& [address, length] : ranges)
		if (m_rtts.invalidate_memory_range(address, length))
		{
			m_ctx->graphics_state |= rsx::pipeline_state::rtt_config_dirty;
			m_ctx->graphics_state |= rsx::pipeline_state::vertex_program_state_dirty;
			m_ctx->graphics_state |= rsx::pipeline_state::fragment_program_state_dirty;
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

void D3D12GSRender::on_invalidate_memory_range(rsx::context*, const utils::address_range32& range, rsx::invalidation_cause cause)
{
	// RSX calls this under its engine/task exclusion, including from the
	// unmapping CPU when the renderer has been stopped for a capture.
	if (cause != rsx::invalidation_cause::unmap)
	{
		synchronize_surface_memory(range.start, range.length(), false);
		return;
	}
	for (u64 key : m_guest_pages.surface_hits(range.start, range.length()))
	{
		if (const auto found = m_watched_surfaces.find(key); found != m_watched_surfaces.end())
		{
			const auto desc = found->second.resource->GetDesc();
			const u64 size = u64(found->second.pitch) * d3d12::guest_size(found->second.resource.Get()).height * (desc.SampleDesc.Count > 1 ? desc.SampleDesc.Count / 2 : 1);
			if (m_rtts.invalidate_memory_range(found->second.address, static_cast<u32>(size)))
				m_ctx->graphics_state |= rsx::pipeline_state::rtt_config_dirty | rsx::pipeline_state::vertex_program_state_dirty | rsx::pipeline_state::fragment_program_state_dirty;
		}
		m_guest_pages.remove(key);
		m_watched_surfaces.erase(key);
	}
	m_texture_cache.invalidate_range(range.start, range.length());
	if (m_rtts.invalidate_memory_range(range.start, range.length()))
		m_ctx->graphics_state |= rsx::pipeline_state::rtt_config_dirty | rsx::pipeline_state::vertex_program_state_dirty | rsx::pipeline_state::fragment_program_state_dirty;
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
	m_cpu_access_queue.pump([&](u32 address, u32 length, bool write)
	{
		synchronize_surface_memory(address, length, write);
	}, [&]
	{
		if (m_ctx->rsxthr->external_interrupt_lock)
		{
			m_ctx->rsxthr->wait_pause();
		}
	});
}

void D3D12GSRender::watch_bound_surfaces(bool dirty, bool force_dirty)
{
	d3d12::set_sample_positions(m_device.Get(), get_current_resource_storage().command_list.Get(), m_active_sample_pattern);
	const auto watch = [&](u32 address, ID3D12Resource* image, u32 pitch, bool depth, bool may_write)
	{
		if (!image) return;
        const u64 key = (1ull << 63) | reinterpret_cast<u64>(image);
        if (auto found = m_watched_surfaces.find(key); found != m_watched_surfaces.end())
        {
            // Resource shape and guest mapping were validated when registered.
            // Unmap/write invalidation removes the watch before reuse. Avoid
            // rescanning the same guest pages for every draw of an attachment.
            if (dirty && may_write && !found->second.dirty)
            {
                const auto shape = image->GetDesc();
                const u64 rows = u64(d3d12::guest_size(image).height) * (shape.SampleDesc.Count > 1 ? shape.SampleDesc.Count / 2 : 1);
                found->second.dirty = true;
                m_guest_pages.set(key, found->second.address, u64(found->second.pitch)*rows, d3d12::guest_protection::inaccessible, true);
            }
            return;
        }
		const auto desc = image->GetDesc();
		const u64 rows = u64(d3d12::guest_size(image).height) * (desc.SampleDesc.Count > 1 ? desc.SampleDesc.Count / 2 : 1);
		const u64 size = u64(pitch) * rows;
		const bool valid_size = size && size <= UINT32_MAX;
		const bool writable = valid_size && vm::check_addr(address, vm::page_writable, static_cast<u32>(size));
		ensure(writable);

		if (m_ctx->rsxthr->get_tiled_memory_region(utils::address_range32::start_length(address, static_cast<u32>(size))))
			fmt::throw_exception("D3D12 guest surface tiling/coherence is not implemented");
		for (const auto& [other_key, other] : m_watched_surfaces)
		{
			if (other_key == key) continue;
			const auto other_desc = other.resource->GetDesc();
			const u64 other_size = u64(other.pitch) * d3d12::guest_size(other.resource.Get()).height * (other_desc.SampleDesc.Count > 1 ? other_desc.SampleDesc.Count / 2 : 1);
			if (u64(other.address) < u64(address) + size && u64(address) < u64(other.address) + other_size)
				fmt::throw_exception("D3D12 simultaneous overlapping guest surface attachments are unsupported");
		}
		m_watched_surfaces[key] = {image, address, pitch, m_framebuffer_layout.color_format,
			m_framebuffer_layout.depth_format, depth, dirty && may_write};
		m_guest_pages.set(key, address, size, dirty && may_write ? d3d12::guest_protection::inaccessible : d3d12::guest_protection::readonly, true);
	};
	for (u32 i = 0; i < 4; ++i)
		watch(m_rtts.m_bound_render_targets[i].first, m_rtts.m_bound_render_targets[i].second,
			m_framebuffer_layout.actual_color_pitch[i], false, force_dirty || m_ctx->register_state->color_mask_r(i) || m_ctx->register_state->color_mask_g(i) || m_ctx->register_state->color_mask_b(i) || m_ctx->register_state->color_mask_a(i));
	watch(m_rtts.m_bound_depth_stencil.first, m_rtts.m_bound_depth_stencil.second,
		m_framebuffer_layout.actual_zeta_pitch, true, force_dirty || d3d12::depth_may_write(m_ctx->register_state->depth_test_enabled(),m_ctx->register_state->depth_write_enabled(),m_ctx->register_state->stencil_test_enabled()));
}

ID3D12Resource* D3D12GSRender::volume_alias_source(u32 address,u32 width,u32 height,u32 depth,u32 pitch)
{
    auto* image=m_rtts.get_texture_from_render_target_if_applicable(address);
    if(!image)return nullptr;
    const auto guest=d3d12::guest_size(image);const auto desc=image->GetDesc();
    if(guest.width!=desc.Width||guest.height!=desc.Height)
    {
        // A byte reinterpretation as 3D cannot consume scaled 2D rows.
        synchronize_surface_memory(address,1,false);return nullptr;
    }
    const auto found=m_watched_surfaces.find((1ull<<63)|reinterpret_cast<u64>(image));
    if(found==m_watched_surfaces.end() || found->second.address!=address)return nullptr;
    return d3d12::volume_alias_supported(image->GetDesc(),width,height,depth,pitch,found->second.pitch)?image:nullptr;
}

void D3D12GSRender::synchronize_surface_memory(u32 address, u32 length, bool write)
{
    d3d12::profile::scope profiling(d3d12::profile::coherence);
	ensure(m_ctx->rsxthr->is_current_thread() || m_ctx->rsxthr->is_stopped());
	const auto keys = m_guest_pages.surface_hits(address, length);
	for (const u64 key : keys)
	{
		auto found = m_watched_surfaces.find(key);
		if (found == m_watched_surfaces.end()) continue;
		auto& record = found->second;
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
		const u32 rows = d3d12::guest_size(record.resource.Get()).height * (desc.SampleDesc.Count > 1 ? desc.SampleDesc.Count / 2 : 1);
		if (record.dirty)
		{
            d3d12::profile::download(record.address,::narrow<u32>(u64(record.pitch)*rows),static_cast<unsigned>(desc.Format),::narrow<u32>(desc.Width),desc.Height,record.is_depth);
			bool bound = m_rtts.m_bound_depth_stencil.second == record.resource.Get();
			for (const auto& attachment : m_rtts.m_bound_render_targets) bound |= attachment.second == record.resource.Get();
			const auto state = bound ? (record.is_depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET)
				: D3D12_RESOURCE_STATE_GENERIC_READ;
			std::vector<std::byte> bytes;
			if (record.is_depth)
			{
				auto planes = rsx::download_depth_surface(record.resource.Get(), record.depth, m_device.Get(),
					m_command_queue.Get(), m_readback_resources, get_current_resource_storage(), state, m_active_sample_pattern, &m_sample_pipeline_cache);
				if (!planes[1].empty())
					for (usz i = 0; i < planes[1].size(); ++i) planes[0][i * 4 + 3] = planes[1][i];
				bytes = std::move(planes[0]);
			}
			else bytes = rsx::download_color_surface(record.resource.Get(), record.color, m_device.Get(),
				m_command_queue.Get(), m_readback_resources, get_current_resource_storage(), state, m_active_sample_pattern, &m_sample_pipeline_cache);
			d3d12::runtime::surface_readback_bytes+=bytes.size();
			ensure(rows && bytes.size() % rows == 0);
			const usz row_bytes = bytes.size() / rows;
			ensure(row_bytes <= record.pitch);
			ensure(vm::check_addr(record.address, vm::page_writable, static_cast<u32>(u64(record.pitch) * rows)));
			auto* destination = vm::get_super_ptr<std::byte>(record.address);
			for (u32 row = 0; row < rows; ++row)
				std::memcpy(destination + usz(row) * record.pitch, bytes.data() + usz(row) * row_bytes, row_bytes);
			m_texture_cache.invalidate_range(record.address, static_cast<u32>(u64(record.pitch) * rows));
			record.dirty = false;
		}
		if (write)
		{
			if (m_rtts.invalidate_memory_range(record.address, static_cast<u32>(u64(record.pitch) * rows)))
				m_ctx->graphics_state |= rsx::pipeline_state::rtt_config_dirty | rsx::pipeline_state::vertex_program_state_dirty | rsx::pipeline_state::fragment_program_state_dirty;
			m_guest_pages.remove(key);
			m_watched_surfaces.erase(found);
		}
		else m_guest_pages.set(key, record.address, u64(record.pitch) * rows, d3d12::guest_protection::readonly, true);
	}
	// Invalidate even when no render target overlaps: guest writes can target
	// texture-only ranges. Keep renderer-local and queued CPU access identical.
	if (write) m_texture_cache.invalidate_range(address, length);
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

