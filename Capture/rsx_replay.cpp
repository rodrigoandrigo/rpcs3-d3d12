#include "stdafx.h"
#include "rsx_replay.h"

#include "Emu/System.h"
#include "Emu/Cell/ErrorCodes.h"
#include "Emu/Cell/lv2/sys_rsx.h"
#include "Emu/Cell/lv2/sys_memory.h"
#include "Emu/RSX/RSXThread.h"
#include "Emu/RSX/GCM.h"
#include "Emu/RSX/Utils/rsx_utils.h"

#include "util/asm.hpp"

#include <thread>

#include "Emu/RSX/NV47/HW/context_accessors.define.h"

namespace rsx
{
	static void append_method(frame_capture_data& capture, u32 method, u32 arg)
	{
		// Capture v6 stores one argument per entry. Start a fresh packet for
		// every write, so a memory update at a packet boundary is legal.
		frame_capture_data::replay_command cmd;
		cmd.rsx_command = {(1u << 18) | (method << 2), arg};
		capture.replay_commands.emplace_back(std::move(cmd));
	}

	std::unique_ptr<frame_capture_data> make_fifo_reference_replay(u32 first, u32 final)
	{
		auto capture = std::make_unique<frame_capture_data>();
		capture->reg_state.reset();
		append_method(*capture, NV406E_SET_REFERENCE, first);
		append_method(*capture, NV406E_SET_REFERENCE, final);
		return capture;
	}

	static constexpr u32 parity_clear_report_offset = 0x10;

	std::unique_ptr<frame_capture_data> make_pitched_clear_replay(std::span<const u8> request)
	{
		if (request.size() != parity_clear_request_bytes)
			return {};

		const auto word = [&](usz i)
		{
			return u32{request[i]} | (u32{request[i + 1]} << 8) |
				(u32{request[i + 2]} << 16) | (u32{request[i + 3]} << 24);
		};
		const u32 color = word(0), zeta = word(4);
		const auto initial_guest = request.subspan(8);

		auto capture = std::make_unique<frame_capture_data>();
		capture->reg_state.reset();
		const auto emit = [&](u32 method, u32 value) { append_method(*capture, method, value); };

		// Install both guest snapshots before even the first method runs.
		emit(NV4097_SET_CONTEXT_DMA_COLOR_A, CELL_GCM_CONTEXT_DMA_MEMORY_FRAME_BUFFER);
		for (u32 plane = 0; plane < 2; plane++)
		{
			const auto src = initial_guest.subspan(plane * parity_clear_plane_bytes, parity_clear_plane_bytes);
			frame_capture_data::memory_block_data bytes;
			bytes.data.assign(src.begin(), src.end());
			// A repeated payload may deduplicate; use the index actually stored.
			const auto data = capture->memory_data_map.emplace(std::move(bytes), u64{plane} + 1).first;
			const frame_capture_data::memory_block key{
				plane == 0 ? parity_clear_color_offset : parity_clear_zeta_offset,
				CELL_GCM_LOCATION_LOCAL, data->second};
			capture->memory_map.emplace(key, u64{plane} + 1);
			capture->replay_commands.front().memory_state.emplace(u64{plane} + 1);
		}
		// Initialize the local report sink to a value no no-draw query can
		// produce, so a lost GET_REPORT cannot look like a zero count.
		{
			frame_capture_data::memory_block_data bytes;
			bytes.data.assign(sizeof(CellGcmReportData), 0xff);
			constexpr u64 id = 3;
			capture->memory_data_map.emplace(std::move(bytes), id);
			capture->memory_map.emplace(frame_capture_data::memory_block{parity_clear_report_offset,
				CELL_GCM_CONTEXT_DMA_REPORT_LOCATION_LOCAL, id}, id);
			capture->replay_commands.front().memory_state.emplace(id);
		}
		emit(NV4097_SET_CONTEXT_DMA_ZETA, CELL_GCM_CONTEXT_DMA_MEMORY_FRAME_BUFFER);
		emit(NV4097_SET_SURFACE_COLOR_AOFFSET, parity_clear_color_offset);
		emit(NV4097_SET_SURFACE_ZETA_OFFSET, parity_clear_zeta_offset);
		emit(NV4097_SET_SURFACE_PITCH_A, parity_clear_pitch);
		emit(NV4097_SET_SURFACE_PITCH_Z, parity_clear_pitch);
		emit(NV4097_SET_SURFACE_COLOR_TARGET, CELL_GCM_SURFACE_TARGET_0);
		emit(NV4097_SET_SURFACE_FORMAT, CELL_GCM_SURFACE_A8R8G8B8 |
			(CELL_GCM_SURFACE_Z24S8 << 5) | (CELL_GCM_SURFACE_PITCH << 8) | (4u << 16) | (4u << 24));
		constexpr u32 bounds = parity_clear_extent << 16;
		emit(NV4097_SET_SURFACE_CLIP_HORIZONTAL, bounds);
		emit(NV4097_SET_SURFACE_CLIP_VERTICAL, bounds);
		emit(NV4097_SET_SCISSOR_HORIZONTAL, bounds);
		emit(NV4097_SET_SCISSOR_VERTICAL, bounds);
		emit(NV4097_SET_STENCIL_MASK, 0xff);
		emit(NV4097_SET_COLOR_CLEAR_VALUE, color);
		emit(NV4097_SET_ZSTENCIL_CLEAR_VALUE, zeta);
		emit(NV4097_CLEAR_SURFACE, CELL_GCM_CLEAR_Z | CELL_GCM_CLEAR_S |
			CELL_GCM_CLEAR_R | CELL_GCM_CLEAR_G | CELL_GCM_CLEAR_B | CELL_GCM_CLEAR_A);
		emit(NV4097_SET_CONTEXT_DMA_REPORT, CELL_GCM_CONTEXT_DMA_REPORT_LOCATION_LOCAL);
		emit(NV4097_GET_REPORT, (CELL_GCM_ZPASS_PIXEL_CNT << 24) | parity_clear_report_offset);
		emit(NV406E_SET_REFERENCE, parity_clear_reference);
		return capture;
	}

	std::vector<u8> collect_pitched_clear_result(thread& render, context& ctx)
	{
		if (!ctx.fifo.ctrl || ctx.fifo.ctrl->ref != parity_clear_reference ||
			!render.sync_replay_guest_data())
			return {};

		const u32 color = get_address(&ctx, parity_clear_color_offset, CELL_GCM_LOCATION_LOCAL, parity_clear_plane_bytes);
		const u32 zeta = get_address(&ctx, parity_clear_zeta_offset, CELL_GCM_LOCATION_LOCAL, parity_clear_plane_bytes);
		if (!vm::check_addr(color, vm::page_readable, parity_clear_plane_bytes) ||
			!vm::check_addr(zeta, vm::page_readable, parity_clear_plane_bytes))
			return {};

		// No guest CPU exists in this case and the FIFO is at its last stop.
		// After acknowledged RSX writeback, copy the complete logical guest
		// ranges including pitch gaps; they are part of the memory artifact.
		const u32 report_addr = get_address(&ctx, parity_clear_report_offset, CELL_GCM_CONTEXT_DMA_REPORT_LOCATION_LOCAL,
			sizeof(CellGcmReportData));
		if (!vm::check_addr(report_addr, vm::page_readable, sizeof(CellGcmReportData)))
			return {};
		const u32 report = vm::_ptr<CellGcmReportData>(report_addr)->value;

		std::vector<u8> result(2 * parity_clear_plane_bytes + 2 * sizeof(u32));
		std::memcpy(result.data(), vm::base(color), parity_clear_plane_bytes);
		std::memcpy(result.data() + parity_clear_plane_bytes, vm::base(zeta), parity_clear_plane_bytes);
		for (u32 byte = 0; byte < sizeof(u32); ++byte)
		{
			result[2 * parity_clear_plane_bytes + byte] = static_cast<u8>(parity_clear_reference >> (8 * byte));
			result[2 * parity_clear_plane_bytes + sizeof(u32) + byte] = static_cast<u8>(report >> (8 * byte));
		}
		return result;
	}

	be_t<u32> rsx_replay_thread::allocate_context()
	{
		u32 buffer_size = 4;

		// run through replay commands to figure out how big command buffer needs to be
		for (const auto& rc : frame->replay_commands)
		{
			const u32 count = (rc.rsx_command.first >> 18) & 0x7ff;
			// allocate for register plus w/e number of arguments it has
			buffer_size += (count * 4) + 4;
		}

		// User memory + fifo size
		buffer_size = utils::align<u32>(buffer_size, 0x100000) + 0x10000000;
		// We are not allowed to drain all memory so add a little
		g_fxo->init<lv2_memory_container>(buffer_size + 0x1000000);

		const u32 contextAddr = vm::alloc(sizeof(rsx_context), vm::main);
		if (contextAddr == 0)
			fmt::throw_exception("Capture Replay: context alloc failed");
		const auto contextInfo = vm::ptr<rsx_context>::make(contextAddr);

		// 'fake' initialize usermemory
		sys_memory_allocate(*this, buffer_size, SYS_MEMORY_PAGE_SIZE_1M, contextInfo.ptr(&rsx_context::user_addr));
		ensure((user_mem_addr = contextInfo->user_addr) != 0);

		if (sys_rsx_device_map(*this, contextInfo.ptr(&rsx_context::dev_addr), vm::null, 0x8) != CELL_OK)
			fmt::throw_exception("Capture Replay: sys_rsx_device_map failed!");

		if (sys_rsx_memory_allocate(*this, contextInfo.ptr(&rsx_context::mem_handle), contextInfo.ptr(&rsx_context::mem_addr), 0x0F900000, 0, 0, 0, 0) != CELL_OK)
			fmt::throw_exception("Capture Replay: sys_rsx_memory_allocate failed!");

		if (sys_rsx_context_allocate(*this, contextInfo.ptr(&rsx_context::context_id), contextInfo.ptr(&rsx_context::dma_addr), contextInfo.ptr(&rsx_context::driver_info), contextInfo.ptr(&rsx_context::reports_addr), contextInfo->mem_handle, 0) != CELL_OK)
			fmt::throw_exception("Capture Replay: sys_rsx_context_allocate failed!");

		get_current_renderer()->find_context(contextInfo->context_id)->fw.main_mem_size = buffer_size;

		if (sys_rsx_context_iomap(*this, contextInfo->context_id, 0, user_mem_addr, buffer_size, 0xf000000000000800ull) != CELL_OK)
			fmt::throw_exception("Capture Replay: rsx io mapping failed!");

		return contextInfo->context_id;
	}

	std::vector<u32> rsx_replay_thread::alloc_write_fifo(be_t<u32> /*context_id*/) const
	{
		// copy commands into fifo buffer
		// todo: could change rsx_command to just be values to avoid this loop,
		auto fifo_addr = vm::ptr<u32>::make(user_mem_addr + 0x10000000);
		u32 count = 0;
		std::vector<u32> fifo_stops;
		u32 currentOffset = 0x10000000;
		for (const auto& rc : frame->replay_commands)
		{
			bool hasState = (!rc.memory_state.empty()) || (rc.display_buffer_state != 0) || (rc.tile_state != 0);
			if (hasState)
			{
				if (count != 0)
				{
					// todo: support memory state in the middle of incremented command
					// This shouldn't ever happen as long as captures stay in 'strict' aka non-multidraw mode
					fmt::throw_exception("capture replay: state change not supported between increment commands");
				}

				fifo_stops.emplace_back(currentOffset);
			}

			// spit out command
			if (count == 0)
			{
				count = (rc.rsx_command.first >> 18) & 0x7ff;
				*fifo_addr = rc.rsx_command.first;
				fifo_addr++;
				currentOffset += 4;
			}

			if (count != 0)
			{
				*fifo_addr = rc.rsx_command.second;
				fifo_addr++;
				count--;
				currentOffset += 4;
			}
		}

		fifo_stops.emplace_back(currentOffset);
		return fifo_stops;
	}

	void rsx_replay_thread::apply_frame_state(be_t<u32> context_id, const frame_capture_data::replay_command& replay_cmd)
	{
		// apply memory needed for command
		for (const auto& state : replay_cmd.memory_state)
		{
			auto it = std::find_if(frame->memory_map.begin(), frame->memory_map.end(), FN(x.second == state));
			if (it == frame->memory_map.end())
				fmt::throw_exception("requested memory state for command not found in memory_map");

			const auto& memblock = it->first;
			auto it_data = std::find_if(frame->memory_data_map.begin(), frame->memory_data_map.end(), FN(x.second == memblock.data_state));
			if (it_data == frame->memory_data_map.end())
				fmt::throw_exception("requested memory data state for command not found in memory_data_map");

			const auto& data_block = it_data->first;
			std::memcpy(vm::base(get_address(get_current_renderer()->find_context(context_id), memblock.offset, memblock.location)), data_block.data.data(), data_block.data.size());
		}

		if (replay_cmd.display_buffer_state != 0 && replay_cmd.display_buffer_state != cs.display_buffer_hash)
		{
			auto it = std::find_if(frame->display_buffers_map.begin(), frame->display_buffers_map.end(), FN(x.second == replay_cmd.display_buffer_state));
			if (it == frame->display_buffers_map.end())
				fmt::throw_exception("requested display buffer for command not found");

			const auto& dbstate = it->first;
			for (u32 i = 0; i < dbstate.count; ++i)
			{
				const auto& buf = dbstate.buffers[i];
				if (cs.display_buffer_hash != 0 && memcmp(&cs.buffer_state.buffers[i], &buf, sizeof(rsx::frame_capture_data::buffer_state)) == 0)
					continue;

				cs.buffer_state.buffers[i] = buf;
				sys_rsx_context_attribute(context_id, 0x104, i,
					u64{dbstate.buffers[i].width} << 32 | dbstate.buffers[i].height, u64{dbstate.buffers[i].pitch} << 32 | dbstate.buffers[i].offset, 0);
			}

			cs.display_buffer_hash = replay_cmd.display_buffer_state;
		}

		if (replay_cmd.tile_state != 0 && replay_cmd.tile_state != cs.tile_hash)
		{
			auto it = std::find_if(frame->tile_map.begin(), frame->tile_map.end(), FN(x.second == replay_cmd.tile_state));
			if (it == frame->tile_map.end())
				fmt::throw_exception("requested tile state command not found");

			const auto& tstate = it->first;
			for (u32 i = 0; i < limits::tiles_count; ++i)
			{
				const auto& ti = tstate.tiles[i];
				if (cs.tile_hash != 0 && memcmp(&cs.tile_state.tiles[i], &ti, sizeof(rsx::frame_capture_data::tile_info)) == 0)
					continue;

				cs.tile_state.tiles[i] = ti;
				sys_rsx_context_attribute(context_id, 0x300, i, u64{ti.tile} << 32 | ti.limit, u64{ti.pitch} << 32 | ti.format, 0);
			}

			for (u32 i = 0; i < limits::zculls_count; ++i)
			{
				const auto& zci = tstate.zculls[i];
				if (cs.tile_hash != 0 && memcmp(&cs.tile_state.zculls[i], &zci, sizeof(rsx::frame_capture_data::zcull_info)) == 0)
					continue;

				cs.tile_state.zculls[i] = zci;
				sys_rsx_context_attribute(context_id, 0x301, i, u64{zci.region} << 32 | zci.size, u64{zci.start} << 32 | zci.offset, u64{zci.status0} << 32 | zci.status1);
			}

			cs.tile_hash = replay_cmd.tile_state;
		}
	}

	void rsx_replay_thread::cpu_task()
	{
		be_t<u32> context_id = allocate_context();

		auto fifo_stops = alloc_write_fifo(context_id);

		while (thread_ctrl::state() != thread_state::aborting)
		{
			auto render = get_current_renderer();
			rsx::context* const replay_ctx = render->find_context(context_id);

			// Load registers while the RSX is still idle
			*REGS(replay_ctx) = frame->reg_state;
			replay_ctx->draw_state.pending.set(rsx::draw_state_t::group::all);
			atomic_fence_seq_cst();

			// start up fifo buffer by dumping the put ptr to first stop
			sys_rsx_context_attribute(context_id, 0x001, 0x10000000, fifo_stops[0], 0, 0);

			auto last_flip = render->display_ctrl().get_flip_index();

			// The replayed context's FIFO
			RsxDmaControl* const ctrl = replay_ctx->fifo.ctrl;

			usz stopIdx = 0;
			for (const auto& replay_cmd : frame->replay_commands)
			{
				while (Emu.IsPaused())
					thread_ctrl::wait_for(10'000);

				if (thread_ctrl::state() == thread_state::aborting)
					break;

				// Loop and hunt down our next state change that needs to be done
				if (!(!replay_cmd.memory_state.empty() || (replay_cmd.display_buffer_state != 0) || (replay_cmd.tile_state != 0)))
					continue;

				// Diagnostic state must be applied only at the explicit FIFO
				// boundary. A temporarily idle FIFO is not that boundary.
				while (thread_ctrl::state() != thread_state::aborting &&
					!render->is_stopped() && ctrl->get != fifo_stops[stopIdx] &&
					(completion || !render->is_fifo_idle(replay_ctx)))
				{
					if (Emu.IsPaused())
						thread_ctrl::wait_for(10'000);
					else
						std::this_thread::yield();
				}

				if (thread_ctrl::state() == thread_state::aborting)
					break;
				if (completion)
				{
					if (render->is_stopped())
						return;
					render->pause();
					const bool consumed = render->external_interrupt_ack.load() && ctrl->get == fifo_stops[stopIdx];
					render->unpause();
					if (!consumed)
						fmt::throw_exception("Capture Replay: unexpected FIFO stop for diagnostic replay");
				}

				stopIdx++;

				apply_frame_state(context_id, replay_cmd);

				// move put ptr to next stop
				if (stopIdx >= fifo_stops.size())
					fmt::throw_exception("Capture Replay: StopIdx greater than size of fifo_stops");

				ctrl->put = fifo_stops[stopIdx];
			}

			if (thread_ctrl::state() == thread_state::aborting)
				break;

			// dump put to end of stops, which should have actual end
			u32 end = fifo_stops.back();
			ctrl->put = end;

			while (!render->is_fifo_idle(replay_ctx) && thread_ctrl::state() != thread_state::aborting)
			{
				if (Emu.IsPaused())
					thread_ctrl::wait_for(10'000);
				else
					std::this_thread::yield();
			}

			if (thread_ctrl::state() == thread_state::aborting)
				break;

			if (completion)
			{
				// GET can advance before the last handler returns. Wait for
				// an RSX pause acknowledgement, then let RSX service any
				// synchronization requests issued by the diagnostic exporter.
				render->pause();
				const bool consumed = render->external_interrupt_ack.load() && ctrl->get == end;
				render->unpause();
				if (thread_ctrl::state() == thread_state::aborting || render->is_stopped())
					break;
				if (!consumed)
					fmt::throw_exception("Capture Replay: diagnostic FIFO did not reach its final stop");

				completion(*render, *replay_ctx);
				break;
			}

			// Check if the captured application used syscall instead of a gcm command to flip
			if (render->display_ctrl().get_flip_index() == last_flip)
			{
				// Capture did not include a display flip, flip manually
				render->request_emu_flip(replay_ctx, 1u);
			}

			// random pause to not destroy gpu
			thread_ctrl::wait_for(10'000);
		}

		get_current_cpu_thread()->state += (cpu_flag::exit + cpu_flag::wait);
	}
}
