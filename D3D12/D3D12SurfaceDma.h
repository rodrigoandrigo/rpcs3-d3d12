// Native storage and copy primitives for the common RSX surface DMA map.
// Owning the byte buffers does not by itself make a surface guest-coherent.
#pragma once

#include "D3D12MemoryHelpers.h"
#include "D3D12ResourceStates.h"
#include "Emu/RSX/Common/surface_cache_dma.hpp"
#include "Emu/RSX/Common/surface_row_span.hpp"
#include <cstring>
#include <span>

namespace d3d12
{
	struct surface_dma_commands
	{
		resource_storage& storage;
		ID3D12Device* device;
	};

	struct surface_dma_buffer
	{
		Microsoft::WRL::ComPtr<ID3D12Resource> resource;
		u32 byte_count = 0;

		u32 size() const { return byte_count; }
	};

	struct surface_dma_buffer_traits
	{
		using buffer_object_storage_type = std::unique_ptr<surface_dma_buffer>;
		using buffer_object_type = surface_dma_buffer*;
		using command_list_type = surface_dma_commands;

		static buffer_object_type get(const buffer_object_storage_type& buffer) { return buffer.get(); }

		static buffer_object_storage_type make_buffer(ID3D12Device* device, u32 bytes)
		{
			ensure(bytes);
			auto buffer = std::make_unique<surface_dma_buffer>();
			const auto heap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);
			const auto desc = CD3DX12_RESOURCE_DESC::Buffer(bytes);
			CHECK_HRESULT(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
				D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(buffer->resource.ReleaseAndGetAddressOf())));
			buffer->byte_count = bytes;
			return buffer;
		}

		// Mapped buffers have stable COPY_DEST state between operations.
		// Allocate and pin every object before any barriers or copy calls.
		template <int BlockSize>
		static buffer_object_storage_type make_merged_buffer(command_list_type batch,
			const std::vector<buffer_object_type>& blocks)
		{
			u64 length = 0;
			for (const auto* block : blocks)
				length += block ? block->size() : BlockSize;
			auto result = make_buffer(batch.device, ::narrow<u32>(length));
			auto& refs = batch.storage.recorded_objects;
			refs.hold(batch.device, result->resource.Get());
			for (const auto* block : blocks)
				if (block)
					refs.hold(batch.device, block->resource.Get());

			auto* commands = batch.storage.command_list.Get();
			u64 dst = 0;
			for (const auto* block : blocks)
			{
				if (!block)
				{
					dst += BlockSize; // Empty blocks have no defined texels yet.
					continue;
				}
				D3D12_RESOURCE_BARRIER to_source = CD3DX12_RESOURCE_BARRIER::Transition(block->resource.Get(),
					D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
				barriers::record(commands, 1, &to_source);
				commands->CopyBufferRegion(result->resource.Get(), dst, block->resource.Get(), 0, block->size());
				std::swap(to_source.Transition.StateBefore, to_source.Transition.StateAfter);
				barriers::record(commands, 1, &to_source);
				dst += block->size();
				batch.storage.pending_gpu_work = true;
			}
			return result;
		}

		// Adapter for an already converted/BE packed guest grid. Gaps in
		// pitched rows are omitted instead of overwriting other owners.
		static void upload_guest_rows(command_list_type batch, surface_dma_buffer& buffer,
			const rsx::surface_row_span& layout, std::span<const std::byte> packed, u64 dst, u64 src, u64 length)
		{
			ensure(layout.valid() && packed.size() == layout.packed_bytes());
			ensure(src <= layout.occupied_bytes() && length <= layout.occupied_bytes() - src);
			ensure(dst <= buffer.size() && length <= buffer.size() - dst);
			if (!length)
				return;

			Microsoft::WRL::ComPtr<ID3D12Resource> upload;
			const auto heap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_UPLOAD);
			const auto desc = CD3DX12_RESOURCE_DESC::Buffer(packed.size());
			CHECK_HRESULT(batch.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
				D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(upload.ReleaseAndGetAddressOf())));
			void* pointer = nullptr;
			const D3D12_RANGE no_read{0, 0};
			CHECK_HRESULT(upload->Map(0, &no_read, &pointer));
			std::memcpy(pointer, packed.data(), packed.size());
			const D3D12_RANGE written{0, packed.size()};
			upload->Unmap(0, &written);

			auto& refs = batch.storage.recorded_objects;
			refs.hold(batch.device, buffer.resource.Get());
			refs.hold(batch.device, upload.Get());
			auto* commands = batch.storage.command_list.Get();
			layout.for_each_texel_run(src, length, [&](u64 pitched, u64 packed_offset, u64 copy_bytes)
			{
				commands->CopyBufferRegion(buffer.resource.Get(), dst + pitched - src, upload.Get(), packed_offset, copy_bytes);
				batch.storage.pending_gpu_work = true;
			});
		}
	};

	inline constexpr u32 surface_dma_block_size = 0x400000;
	using surface_dma_map = rsx::surface_cache_dma<surface_dma_buffer_traits, surface_dma_block_size>;
}
