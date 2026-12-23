// Opt-in RSX frame/cost telemetry. This does not queue a GPU readback.
#pragma once

#include "util/types.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <string>
#include <string_view>

namespace rsx::frame_profile
{
	enum class mode : u8 { off, counters, timed };
	enum class metric : u8
	{
		vk_submit_call,
		vk_fence_wait_path,
		d3d12_segments_submit,
		d3d12_queue_wait_event,
		d3d12_frame_wait_event,
		d3d12_vertex_stage_bytes,
		d3d12_vertex_copy_bytes,
		d3d12_tex_upload_row_span_bytes,
		d3d12_surface_writeback_bytes,
		vk_surface_dma_span_bytes,
		vk_graphics_pipeline_link,
		vk_compute_pipeline_link,
		d3d12_graphics_pso_create,
		d3d12_single_pso_hit,
		d3d12_pipeline_library_hit,
		d3d12_present_tail_gpu_duration_ns,
		d3d12_present_tail_gpu_unavailable,
		vk_present_tail_gpu_duration_ns,
		vk_present_tail_gpu_unavailable,
		d3d12_texture_cache_clean,
		d3d12_texture_cache_dirty,
		d3d12_texture_cache_new,
		vk_frame_texture_calls,
		vk_frame_texture_misses,
		d3d12_draw_path,
		d3d12_texture_bank_path,
		d3d12_texture_upload_path,
		d3d12_vertex_upload_path,
		d3d12_coherence_path,
		d3d12_list_close_path,
		d3d12_surface_download_path,
		d3d12_depth_pack_path,
		vk_uwp_present_fence_submit,
		d3d12_readback_direct_submit,
		d3d12_readback_wait_event,
		d3d12_uwp_publish_submit,
		d3d12_gpu_host_present_submit,
		d3d12_sync_upload_submit,
		d3d12_readback_cpu_payload_bytes,
		count,
	};
	inline constexpr std::array names{
		"vk_submit_call", "vk_fence_wait_path", "d3d12_segments_submit",
		"d3d12_queue_wait_event", "d3d12_frame_wait_event",
		"d3d12_vertex_stage_bytes",
		"d3d12_vertex_copy_bytes",
		"d3d12_tex_upload_row_span_bytes",
		"d3d12_surface_writeback_bytes",
		"vk_surface_dma_span_bytes",
		"vk_graphics_pipeline_link",
		"vk_compute_pipeline_link",
		"d3d12_graphics_pso_create",
		"d3d12_single_pso_hit",
		"d3d12_pipeline_library_hit",
		"d3d12_present_tail_gpu_duration_ns",
		"d3d12_present_tail_gpu_unavailable",
		"vk_present_tail_gpu_duration_ns",
		"vk_present_tail_gpu_unavailable",
		"d3d12_texture_cache_clean",
		"d3d12_texture_cache_dirty",
		"d3d12_texture_cache_new",
		"vk_frame_texture_calls",
		"vk_frame_texture_misses",
		"d3d12_draw_path",
		"d3d12_texture_bank_path",
		"d3d12_texture_upload_path",
		"d3d12_vertex_upload_path",
		"d3d12_coherence_path",
		"d3d12_list_close_path",
		"d3d12_surface_download_path",
		"d3d12_depth_pack_path",
		"vk_uwp_present_fence_submit",
		"d3d12_readback_direct_submit",
		"d3d12_readback_wait_event",
		"d3d12_uwp_publish_submit",
		"d3d12_gpu_host_present_submit",
		"d3d12_sync_upload_submit",
		"d3d12_readback_cpu_payload_bytes",
	};
	static_assert(names.size() == static_cast<usz>(metric::count));

	enum class gauge : u8
	{
		d3d12_guest_texture_cache_bytes,
		d3d12_current_slot_refs_bytes,
		vk_bound_texture_cache_bytes,
		vk_bound_surface_cache_bytes,
		count,
	};
	inline constexpr std::array gauge_names{
		"d3d12_guest_texture_cache_bytes",
		"d3d12_current_slot_refs_bytes",
		"vk_bound_texture_cache_bytes",
		"vk_bound_surface_cache_bytes",
	};
	static_assert(gauge_names.size() == static_cast<usz>(gauge::count));

	struct gauge_value
	{
		std::atomic<u64> bytes{~u64{0}};
	};
	inline std::array<gauge_value, gauge_names.size()> live{};

	inline void sample(gauge key, u64 bytes)
	{
		live[static_cast<usz>(key)].bytes.store(bytes, std::memory_order_relaxed);
	}

	struct config
	{
		std::string path;
		mode collection = mode::off;
	};

	inline const config& settings()
	{
		static const config cfg = []
		{
			const char* path = std::getenv("RSX_PARITY_PROFILE_FILE");
			if (!path || !*path)
				return config{};
			const char* requested = std::getenv("RSX_PARITY_PROFILE_MODE");
			const std::string_view value = requested ? requested : "counters";
			if (value == "counters")
				return config{path, mode::counters};
			if (value == "timed")
				return config{path, mode::timed};
			return config{};
		}();
		return cfg;
	}

	struct accumulator
	{
		std::atomic<u64> calls{0}, units{0}, cpu_ns{0};
	};
	inline std::array<accumulator, names.size()> totals{};

	class scope
	{
		metric m_metric;
		mode m_mode;
		u64 m_units;
		std::chrono::steady_clock::time_point m_start{};

	public:
		explicit scope(metric id, u64 units = 1)
			: m_metric(id), m_mode(settings().collection), m_units(units)
		{
			if (m_mode == mode::timed)
				m_start = std::chrono::steady_clock::now();
		}

		scope(const scope&) = delete;
		scope& operator=(const scope&) = delete;

		~scope()
		{
			if (m_mode == mode::off)
				return;
			auto& item = totals[static_cast<usz>(m_metric)];
			item.units.fetch_add(m_units, std::memory_order_relaxed);
			if (m_mode == mode::timed)
			{
				const auto elapsed = std::chrono::steady_clock::now() - m_start;
				item.cpu_ns.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count(),
					std::memory_order_relaxed);
			}
			item.calls.fetch_add(1, std::memory_order_relaxed);
		}
	};

	// Bridge an existing operation or CPU timing scope without measuring twice.
	inline void observe(metric id, u64 units, u64 cpu_ns)
	{
		if (settings().collection == mode::off || id == metric::count)
			return;
		auto& item = totals[static_cast<usz>(id)];
		item.units.fetch_add(units, std::memory_order_relaxed);
		if (cpu_ns && settings().collection == mode::timed)
			item.cpu_ns.fetch_add(cpu_ns, std::memory_order_relaxed);
		item.calls.fetch_add(1, std::memory_order_relaxed);
	}

	inline void count(metric id, u64 units)
	{
		observe(id, units, 0);
	}

}
