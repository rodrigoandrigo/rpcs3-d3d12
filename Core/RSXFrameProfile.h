// Guest-frame boundary writer for the optional RSX cost profile.
#pragma once

#include "RSXFrameProfileCounters.h"
#include "Utilities/File.h"
#include <charconv>

namespace rsx::frame_profile
{
	class writer
	{
		fs::file m_file;
		std::string m_batch;
		u64 m_frames = 0;
		bool m_error = false;

		void number(u64 value)
		{
			char buffer[24];
			const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
			m_batch += ',';
			m_batch.append(buffer, result.ptr);
		}

		bool flush()
		{
			if (m_batch.empty())
				return !m_error;
			if (!m_file || m_file.write(m_batch.data(), m_batch.size()) != m_batch.size())
				m_error = true;
			m_batch.clear();
			return !m_error;
		}

	public:
		explicit writer(const config& cfg) : m_file(cfg.path, fs::write_new)
		{
			m_error = !m_file;
			if (m_error)
				return;
			m_batch.reserve(64 * 1024);
			m_batch = "frame_seq,rsx_boundary_us,context_id,forced,configured_renderer,"
				"rsx_draw_clauses,legacy_submit_requests,legacy_setup_us,legacy_vertex_us,"
				"legacy_texture_us,legacy_draw_us,legacy_flip_us,vertex_cache_requests,"
				"vertex_cache_misses,program_lookups,program_lookups_elided,mode";
			for (std::string_view name : names)
			{
				m_batch += ',';
				m_batch += name;
				m_batch += "_calls_total,";
				m_batch += name;
				m_batch += "_units_total,";
				m_batch += name;
				m_batch += "_cpu_ns_total";
			}
			for (std::string_view name : gauge_names)
			{
				m_batch += ',';
				m_batch += name;
			}
			m_batch += '\n';
			flush();
		}

		~writer() { flush(); }

		template <typename FrameStats>
		bool frame(u64 now_us, u32 context, bool forced, u32 renderer, const FrameStats& stats)
		{
			if (m_error)
				return false;
			m_batch += std::to_string(++m_frames);
			number(now_us);
			number(context);
			number(forced);
			number(renderer);
			number(stats.draw_calls);
			number(stats.submit_count);
			number(stats.setup_time > 0 ? stats.setup_time : 0);
			number(stats.vertex_upload_time > 0 ? stats.vertex_upload_time : 0);
			number(stats.textures_upload_time > 0 ? stats.textures_upload_time : 0);
			number(stats.draw_exec_time > 0 ? stats.draw_exec_time : 0);
			number(stats.flip_time > 0 ? stats.flip_time : 0);
			number(stats.vertex_cache_request_count);
			number(stats.vertex_cache_miss_count);
			number(stats.program_cache_lookups_total);
			number(stats.program_cache_lookups_ellided);
			m_batch += settings().collection == mode::timed ? ",timed" : ",counters";
			// Worker threads can finish operations during the snapshot. These
			// independent monotonic totals are not transactional per frame.
			for (const auto& item : totals)
			{
				number(item.calls.load(std::memory_order_relaxed));
				number(item.units.load(std::memory_order_relaxed));
				number(item.cpu_ns.load(std::memory_order_relaxed));
			}
			for (const auto& value : live)
			{
				const u64 bytes = value.bytes.load(std::memory_order_relaxed);
				if (bytes == ~u64{0})
					m_batch += ',';
				else
					number(bytes);
			}
			m_batch += '\n';
			return m_batch.size() < 32 * 1024 || flush();
		}
	};
}
