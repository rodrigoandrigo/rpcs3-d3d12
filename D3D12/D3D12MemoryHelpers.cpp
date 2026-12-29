#ifdef _MSC_VER
#include "stdafx.h"
#include "D3D12CpuProfile.h"
#include "D3D12SamplerBank.h"
#include "D3D12ResourceStates.h"
#include "D3D12QueueSplitAudit.h"
#include "stdafx_d3d12.h"
#include "D3D12MemoryHelpers.h"
#include "Emu/RSX/Core/RSXFrameProfile.h"
#include "util/vm.hpp"
#include "util/asm.hpp"
#include <limits>


void data_cache::attach_guest_pages(d3d12::guest_pages& pages, u32 context_namespace)
{
	ensure(!m_pages && context_namespace && context_namespace < 0x80000000u);
	m_pages = &pages;
	m_protection_prefix = static_cast<u64>(context_namespace) << 32;
}

u64 data_cache::watch_key(u64 key) const
{
	ensure(key <= 0xffffffffu);
	return m_protection_prefix | key;
}

void data_cache::store_and_protect_data(u64 key, u32 start, size_t size, u8 format, size_t w, size_t h, size_t d, size_t m, ComPtr<ID3D12Resource> data, u64 layout)
{
	ComPtr<ID3D12Device> owner;
	CHECK_HRESULT(data->GetDevice(IID_PPV_ARGS(owner.GetAddressOf())));
	const auto allocation_bytes = d3d12::resource_allocation_bytes(owner.Get(),data.Get());
	ensure(allocation_bytes != UINT64_MAX);
	std::lock_guard lock(m_mut);
	m_usage.record(key, allocation_bytes);
	m_address_to_data[key] = std::make_pair(texture_entry(format, w, h, d, m, layout), data);
	protect_data_locked(key, start, size);
}

void data_cache::protect_data(u64 key, u32 start, size_t size)
{
	std::lock_guard lock(m_mut);
	protect_data_locked(key, start, size);
}

void data_cache::protect_data_locked(u64 key, u32 start, size_t size)
{
	auto it = m_address_to_data.find(key);
	ensure(it != m_address_to_data.end());
	it->second.first.m_is_dirty = false;
	/// align start to 4096 byte
	static const u32 memory_page_size = 4096;
	if (!size || size > (1ull << 32) - start)
		fmt::throw_exception("Invalid D3D12 texture protection range");
	u32 protected_range_start = start & ~(memory_page_size - 1);
	const u64 range_end = utils::align(static_cast<u64>(start) + size, static_cast<u64>(memory_page_size));
	if (range_end > (1ull << 32)) fmt::throw_exception("Invalid D3D12 texture protection range");
	u32 protected_range_size = ::narrow<u32>(range_end - protected_range_start);
	m_protected_ranges.remove_if([&](const auto& range) { return std::get<0>(range) == key; });
	m_protected_ranges.push_back(std::make_tuple(key, protected_range_start, protected_range_size));
	ensure(m_pages);
	m_pages->set(watch_key(key), protected_range_start, protected_range_size, d3d12::guest_protection::readonly, false);
}

bool data_cache::invalidate_address(u32 addr)
{
    return invalidate_range(addr, 1);
}

bool data_cache::invalidate_range(u32 addr, u32 length)
{
    std::lock_guard lock(m_mut);
    bool handled = false;
    // Watches are page aligned: invalidate every alias of the written page,
    // while unrelated textures retain both their data and protection.
    for (auto it = m_protected_ranges.begin(); it != m_protected_ranges.end();)
    {
        const auto [key, start, size] = *it;
        if (length && static_cast<u64>(start) < static_cast<u64>(addr) + length &&
            static_cast<u64>(start) + size > addr)
        {
            if (auto entry = m_address_to_data.find(key); entry != m_address_to_data.end())
                entry->second.first.m_is_dirty = true;
            m_pages->remove(watch_key(key));
            it = m_protected_ranges.erase(it);
            handled = true;
        }
        else ++it;
    }
    return handled;
}

std::optional<std::pair<texture_entry, ComPtr<ID3D12Resource>>> data_cache::find_data_if_available(u64 key)
{
    std::lock_guard lock(m_mut);
    const auto it = m_address_to_data.find(key);
    if (it == m_address_to_data.end()) return std::nullopt;
    m_usage.touch(key);
    return it->second; // owning snapshot: never return a map pointer after unlock
}

u64 data_cache::owned_bytes()
{
	std::lock_guard lock(m_mut);
	return m_usage.bytes();
}

void data_cache::unprotect_all()
{
	std::lock_guard lock(m_mut);
	for (auto &protectedTexture : m_protected_ranges)
	{
		m_pages->remove(watch_key(std::get<0>(protectedTexture)));
	}
	m_protected_ranges.clear();
}

void data_cache::remove_protection_locked(u64 key)
{
	if (m_pages) m_pages->remove(watch_key(key));
	m_protected_ranges.remove_if([&](const auto& range) { return std::get<0>(range) == key; });
}

ComPtr<ID3D12Resource> data_cache::remove_from_cache(u64 key)
{
	std::lock_guard lock(m_mut);
	const auto it = m_address_to_data.find(key);
	if (it == m_address_to_data.end()) return {};
	auto result = it->second.second;
	remove_protection_locked(key);
	m_usage.erase(key);
	m_address_to_data.erase(it);
	return result;
}

std::vector<ComPtr<ID3D12Resource>> data_cache::trim_to_budget(u64 budget)
{
	std::lock_guard lock(m_mut);
	std::vector<ComPtr<ID3D12Resource>> retired;
	while (m_usage.bytes() > budget)
	{
		const auto key = m_usage.oldest();
		ensure(key);
		const auto it = m_address_to_data.find(*key);
		ensure(it != m_address_to_data.end());
		retired.push_back(it->second.second);
		remove_protection_locked(*key);
		m_usage.erase(*key);
		m_address_to_data.erase(it);
	}
	return retired;
}

void resource_storage::reserve_draw_descriptors(size_t resources, size_t samplers)
{
	ensure(resources <= 50000 && samplers <= 2048);
	if (resources > 50000 - descriptors_heap_index)
	{
		ComPtr<ID3D12DescriptorHeap> next;
		const D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
			50000, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
		CHECK_HRESULT(m_device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(next.GetAddressOf())));
		retired_descriptor_heaps.push_back(descriptors_heap);
		descriptors_heap = std::move(next);
		descriptors_heap_index = 0;
	}
	if (samplers > 2048 - current_sampler_index)
	{
		if (sampler_descriptors_heap_index == 0)
			sampler_descriptors_heap_index = 1;
		else
		{
			ComPtr<ID3D12DescriptorHeap> next;
			const D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER,
				2048, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
			CHECK_HRESULT(m_device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(next.GetAddressOf())));
			retired_descriptor_heaps.push_back(sampler_descriptor_heap[1]);
			sampler_descriptor_heap[1] = std::move(next);
		}
		current_sampler_index = 0;
	}
}

void resource_storage::reset()
{
    if(submissions_unretired || in_use)
        throw std::logic_error("D3D12 frame storage reset without confirmed GPU completion");
    for(auto& heap:sampler_descriptor_heap)d3d12::reset_sampler_bank(heap.Get());
    d3d12::reset_texture_bank(descriptors_heap.Get());
    segments.clear_completed();
    retired_command_lists.clear();
    submitted_command_list = false;
	descriptors_heap_index = 0;
	current_sampler_index = 0;
	sampler_descriptors_heap_index = 0;
	render_targets_descriptors_heap_index = 0;
	depth_stencil_descriptor_heap_index = 0;

	CHECK_HRESULT(command_allocator->Reset());
	set_new_command_list();
}

void resource_storage::close(const char* context)
{
    d3d12::profile::scope profiling(d3d12::profile::close);
    trace.note("Close",submissions,descriptors_heap_index,current_sampler_index,retired_command_lists.size());
    d3d12::runtime::close_context=context;
    d3d12::runtime::command_descriptors=static_cast<unsigned>(descriptors_heap_index);
    d3d12::runtime::command_samplers=static_cast<unsigned>(current_sampler_index);
    d3d12::runtime::command_segments=static_cast<unsigned>(segments.pending());
    d3d12::runtime::command_list_generation=submissions;
    d3d12::runtime::command_retired_lists=static_cast<unsigned>(retired_command_lists.size());
    d3d12::runtime::last_operation="command_list.Close";
    const HRESULT result=d3d12::barriers::valid_to_submit(command_list.Get()) ? command_list->Close() : E_INVALIDARG;
    // Semaphore-heavy workloads can close hundreds of lists per frame. Keep
    // validation/history collection hot, but format JSON only at presentation,
    // periodically, or on every failure. A rejected Close always gets its exact list.
    static thread_local u64 next_snapshot_ms=0,close_count=0,snapshot_count=0,snapshot_us=0;
    ++close_count;const auto snapshot_ms=d3d12::runtime::now_ms();
    if(FAILED(result)||snapshot_ms>=next_snapshot_ms||std::strcmp(context,"guest_present")==0)
    {
        const auto start=steady_clock::now();
        auto commands=trace.json();commands.pop_back();
        commands+=fmt::format(",\"capture_context\":\"%s\",\"capture_generation\":%llu,\"capture_ms\":%llu,\"close_count\":%llu,\"snapshot_count\":%llu,\"snapshot_us\":%llu}",
            context,submissions,snapshot_ms,close_count,++snapshot_count,snapshot_us);
        d3d12::runtime::publish_command_trace(std::move(commands));
        d3d12::runtime::publish_resource_trace(d3d12::barriers::json(command_list.Get()));
        snapshot_us+=std::chrono::duration_cast<std::chrono::microseconds>(steady_clock::now()-start).count();
        next_snapshot_ms=snapshot_ms+500;
    }

    if(FAILED(result))rsx_log.error("D3D12 Close failed: context=%s submissions=%llu resources=%llu samplers=%llu retired_lists=%llu pending=%u",context,submissions,descriptors_heap_index,current_sampler_index,retired_command_lists.size(),pending_gpu_work);
    check_hresult(result,"command_list.Close");
}

void resource_storage::set_new_command_list(bool completed)
{
    CHECK_HRESULT(m_device->GetDeviceRemovedReason());
    if (completed)
    {
        submitted_command_list=false;
        confirm_queue_completion(); // Explicit fence evidence at the call site.
    }
    if (submitted_command_list)
    {
        // A queued list must retain its identity until GPU completion. Some
        // console drivers reject resetting/resubmitting the same live object.
        ComPtr<ID3D12GraphicsCommandList> next;
        CHECK_HRESULT(m_device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,command_allocator.Get(),nullptr,IID_PPV_ARGS(&next)));
        retired_command_lists.push_back(std::move(command_list));
        command_list=std::move(next);submitted_command_list=false;
    }
    else CHECK_HRESULT(command_list->Reset(command_allocator.Get(), nullptr));
	pending_gpu_work = false;
    d3d12::barriers::reset(command_list.Get());
    trace.reset();

	ID3D12DescriptorHeap *descriptors[] =
	{
		descriptors_heap.Get(),
		sampler_descriptor_heap[sampler_descriptors_heap_index].Get(),
	};
	command_list->SetDescriptorHeaps(2, descriptors);
}

HRESULT resource_storage::split_command_list(std::uint64_t boundary)
{
    if(!d3d12::barriers::valid_to_submit(command_list.Get()))
        return E_INVALIDARG;
    const auto hr=segments.split(m_device,command_allocator,command_list,boundary);
    if(hr==S_OK)
    {
        trace.reset();
        ID3D12DescriptorHeap* heaps[]{descriptors_heap.Get(),sampler_descriptor_heap[sampler_descriptors_heap_index].Get()};
        command_list->SetDescriptorHeaps(2,heaps);
    }
    return hr;
}
void resource_storage::note_submission()
{
    submissions_unretired = true;
    ++submissions;if(submission_epoch)++*submission_epoch;
}
void resource_storage::execute(ID3D12CommandQueue* queue,const d3d12::command_segment* insertion,const d3d12::command_replacement* replacement)
{
    CHECK_HRESULT(d3d12::barriers::valid_to_submit(command_list.Get()) &&
        (!insertion || d3d12::barriers::valid_to_submit(insertion->commands.Get())) &&
        (!replacement || d3d12::barriers::valid_to_submit(replacement->segment.commands.Get())) ? S_OK : E_INVALIDARG);
    segments.submit(queue,command_list.Get(),insertion,replacement,[&](auto lists, UINT count)
    {
        // Ownership is committed by segments.submit before this callback.
        note_submission();
        submitted_command_list = true;
        pending_gpu_work = false;
        rsx::frame_profile::count(rsx::frame_profile::metric::d3d12_segments_submit, count);
        if (on_submitted) on_submitted(queue, lists, count);
    }, split_audit
        ? std::function<void(ID3D12GraphicsCommandList* const*,UINT)>(
            [&](auto lists, UINT count) { split_audit->before_submit(queue, lists, count); })
        : std::function<void(ID3D12GraphicsCommandList* const*,UINT)>{});
}
void resource_storage::execute_pending(ID3D12CommandQueue* queue)
{
    segments.submit(queue,nullptr,nullptr,nullptr,[&](auto lists, UINT count)
    {
        note_submission();
        rsx::frame_profile::count(rsx::frame_profile::metric::d3d12_segments_submit, count);
        if (on_submitted) on_submitted(queue, lists, count);
    }, split_audit
        ? std::function<void(ID3D12GraphicsCommandList* const*,UINT)>(
            [&](auto lists, UINT count) { split_audit->before_submit(queue, lists, count); })
        : std::function<void(ID3D12GraphicsCommandList* const*,UINT)>{});
}

void resource_storage::init(ID3D12Device *device)
{
	in_use = false;
	m_device = device;
	ram_framebuffer = nullptr;
	// Create a global command allocator
	CHECK_HRESULT(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(command_allocator.GetAddressOf())));

	CHECK_HRESULT(m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, command_allocator.Get(), nullptr, IID_PPV_ARGS(command_list.GetAddressOf())));
	CHECK_HRESULT(command_list->Close());

	D3D12_DESCRIPTOR_HEAP_DESC descriptor_heap_desc = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 50000, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE };
	CHECK_HRESULT(device->CreateDescriptorHeap(&descriptor_heap_desc, IID_PPV_ARGS(&descriptors_heap)));

	D3D12_DESCRIPTOR_HEAP_DESC sampler_heap_desc = { D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER , 2048, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE };
	CHECK_HRESULT(device->CreateDescriptorHeap(&sampler_heap_desc, IID_PPV_ARGS(&sampler_descriptor_heap[0])));
	CHECK_HRESULT(device->CreateDescriptorHeap(&sampler_heap_desc, IID_PPV_ARGS(&sampler_descriptor_heap[1])));

	D3D12_DESCRIPTOR_HEAP_DESC ds_descriptor_heap_desc = { D3D12_DESCRIPTOR_HEAP_TYPE_DSV , 10000};
	CHECK_HRESULT(device->CreateDescriptorHeap(&ds_descriptor_heap_desc, IID_PPV_ARGS(&depth_stencil_descriptor_heap)));

	D3D12_DESCRIPTOR_HEAP_DESC rtv_descriptor_heap_desc = { D3D12_DESCRIPTOR_HEAP_TYPE_RTV , 10000 };
	CHECK_HRESULT(device->CreateDescriptorHeap(&rtv_descriptor_heap_desc, IID_PPV_ARGS(&render_targets_descriptors_heap)));

	frame_finished_handle = CreateEventEx(nullptr, FALSE, FALSE, EVENT_MODIFY_STATE | SYNCHRONIZE);
	if (!frame_finished_handle) CHECK_HRESULT(HRESULT_FROM_WIN32(GetLastError()));
	fence_value = 0;
	CHECK_HRESULT(device->CreateFence(fence_value++, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(frame_finished_fence.GetAddressOf())));
}

void resource_storage::begin_present_timestamp(ID3D12CommandQueue* queue)
{
	using namespace rsx::frame_profile;
	if (settings().collection != mode::timed || profile_timestamp_pending)
		return;
	if (!profile_timestamp_initialized)
	{
		profile_timestamp_initialized = true;
		const D3D12_QUERY_HEAP_DESC queries{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2, 0};
		const auto heap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_READBACK);
		const auto buffer = CD3DX12_RESOURCE_DESC::Buffer(2 * sizeof(UINT64));
		if (FAILED(queue->GetTimestampFrequency(&profile_timestamp_frequency)) || !profile_timestamp_frequency ||
			FAILED(m_device->CreateQueryHeap(&queries, IID_PPV_ARGS(profile_timestamp_heap.GetAddressOf()))) ||
			FAILED(m_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
				D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(profile_timestamp_readback.GetAddressOf()))))
		{
			profile_timestamp_heap.Reset();
			profile_timestamp_readback.Reset();
			count(metric::d3d12_present_tail_gpu_unavailable, 1);
			return;
		}
	}
	if (profile_timestamp_heap)
	{
		command_list->EndQuery(profile_timestamp_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
		profile_timestamp_open = true;
	}
}

void resource_storage::end_present_timestamp()
{
	if (!profile_timestamp_open)
		return;
	command_list->EndQuery(profile_timestamp_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
	command_list->ResolveQueryData(profile_timestamp_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2,
		profile_timestamp_readback.Get(), 0);
	profile_timestamp_open = false;
	profile_timestamp_pending = true;
}

void resource_storage::retire_present_timestamp()
{
	using namespace rsx::frame_profile;
	if (!profile_timestamp_pending)
		return;
	profile_timestamp_pending = false;
	const D3D12_RANGE read{0, 2 * sizeof(UINT64)};
	void* bytes = nullptr;
	if (FAILED(profile_timestamp_readback->Map(0, &read, &bytes)) || !bytes)
	{
		count(metric::d3d12_present_tail_gpu_unavailable, 1);
		return;
	}
	UINT64 ticks[2]{};
	std::memcpy(ticks, bytes, sizeof(ticks));
	const D3D12_RANGE written{0, 0};
	profile_timestamp_readback->Unmap(0, &written);
	if (ticks[1] < ticks[0])
	{
		count(metric::d3d12_present_tail_gpu_unavailable, 1);
		return;
	}
	const long double elapsed_ns = static_cast<long double>(ticks[1] - ticks[0]) * 1.0e9L / profile_timestamp_frequency;
	if (elapsed_ns >= static_cast<long double>((std::numeric_limits<u64>::max)()))
	{
		count(metric::d3d12_present_tail_gpu_unavailable, 1);
		return;
	}
	count(metric::d3d12_present_tail_gpu_duration_ns, static_cast<u64>(elapsed_ns));
}

void resource_storage::wait_and_clean()
{
    d3d12::profile::scope profiling(d3d12::profile::frame_wait);
	if (in_use)
	{
		for (;;)
		{
			const auto completed = frame_finished_fence->GetCompletedValue();
			if (completed == UINT64_MAX)
			{
				CHECK_HRESULT(m_device->GetDeviceRemovedReason());
				CHECK_HRESULT(DXGI_ERROR_DEVICE_REMOVED);
			}
			if (completed >= fence_value - 1)
				break;
			DWORD wait_result;
			{
				rsx::frame_profile::scope profile(rsx::frame_profile::metric::d3d12_frame_wait_event);
				wait_result = WaitForSingleObjectEx(frame_finished_handle, 1000, FALSE);
			}
			if (wait_result == WAIT_FAILED)
				CHECK_HRESULT(HRESULT_FROM_WIN32(GetLastError()));
			CHECK_HRESULT(m_device->GetDeviceRemovedReason());
		}
		CHECK_HRESULT(m_device->GetDeviceRemovedReason());
		retire_present_timestamp();
		confirm_queue_completion();
		in_use = false;
	}
	else
	{
		if (submissions_unretired)
			throw std::logic_error("D3D12 frame storage without a frame fence still has submitted work");
		CHECK_HRESULT(command_list->Close());
	}
	reset();

	dirty_textures.clear();
	retired_surfaces.clear();
	temporary_passes.clear();
	retired_descriptor_heaps.clear();
	recorded_objects.clear_completed();

	ram_framebuffer = nullptr;
}

void resource_storage::release()
{
    segments.discard_after_completion();
	dirty_textures.clear();
	retired_surfaces.clear();
	temporary_passes.clear();
	retired_descriptor_heaps.clear();
	recorded_objects.clear_completed();
	// NOTE: Should be released only after gfx pipeline last command has been finished.
	CloseHandle(frame_finished_handle);
}

#endif
