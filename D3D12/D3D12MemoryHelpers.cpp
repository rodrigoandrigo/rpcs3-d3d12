#ifdef _MSC_VER
#include "stdafx.h"
#include "D3D12CpuProfile.h"
#include "D3D12SamplerBank.h"
#include "D3D12ResourceStates.h"
#include "stdafx_d3d12.h"
#include "D3D12MemoryHelpers.h"
#include "util/vm.hpp"
#include "util/asm.hpp"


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
	ensure(pages);
	pages->set(key, protected_range_start, protected_range_size, d3d12::guest_protection::readonly, false);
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
            pages->remove(key);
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

void data_cache::unprotect_all()
{
	std::lock_guard lock(m_mut);
	for (auto &protectedTexture : m_protected_ranges)
	{
		pages->remove(std::get<0>(protectedTexture));
	}
	m_protected_ranges.clear();
}

void data_cache::remove_protection_locked(u64 key)
{
	if (pages) pages->remove(key);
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
    for(auto& heap:sampler_descriptor_heap)d3d12::reset_sampler_bank(heap.Get());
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
    const HRESULT result=command_list->Close();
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
    if (completed) submitted_command_list=false;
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
    ++submissions;if(submission_epoch)++*submission_epoch;
}
void resource_storage::execute(ID3D12CommandQueue* queue,const d3d12::command_segment* insertion,const d3d12::command_replacement* replacement)
{
    if(segments.submit(queue,command_list.Get(),insertion,replacement,[&](auto lists,UINT count){if(on_submitted)on_submitted(queue,lists,count);})){note_submission();submitted_command_list=true;}
    pending_gpu_work = false;
}
void resource_storage::execute_pending(ID3D12CommandQueue* queue)
{
    if(segments.submit(queue,nullptr,nullptr,nullptr,[&](auto lists,UINT count){if(on_submitted)on_submitted(queue,lists,count);}))note_submission();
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

void resource_storage::wait_and_clean()
{
    d3d12::profile::scope profiling(d3d12::profile::frame_wait);
	if (in_use)
	{
		while (frame_finished_fence->GetCompletedValue() < fence_value - 1)
		{
			if (WaitForSingleObjectEx(frame_finished_handle, 1000, FALSE) == WAIT_FAILED)
				CHECK_HRESULT(HRESULT_FROM_WIN32(GetLastError()));
			CHECK_HRESULT(m_device->GetDeviceRemovedReason());
		}
		CHECK_HRESULT(m_device->GetDeviceRemovedReason());
	}
	else
		CHECK_HRESULT(command_list->Close());

	reset();

	dirty_textures.clear();
	temporary_passes.clear();
	retired_descriptor_heaps.clear();
	recorded_objects.clear_completed();

	ram_framebuffer = nullptr;
}

void resource_storage::release()
{
    segments.discard_after_completion();
	dirty_textures.clear();
	temporary_passes.clear();
	retired_descriptor_heaps.clear();
	recorded_objects.clear_completed();
	// NOTE: Should be released only after gfx pipeline last command has been finished.
	CloseHandle(frame_finished_handle);
}

#endif
