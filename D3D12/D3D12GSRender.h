#include "D3D12FeedbackCache.h"
#pragma once

#include <variant>

#include "D3D12Utils.h"
#include "D3D12SamplerBank.h"
#include "D3D12NativeUI.h"
#include "D3D12Queries.h"
#include "D3D12Blit.h"
#include "D3D12MemoryBlit.h"
#include "D3D12DeferredBlit.h"
#include "Emu/Memory/vm.h"
#include "Emu/System.h"
#include "Emu/RSX/Core/RSXRenderBackend.h"
#include "Emu/RSX/Common/ranged_map.hpp"
#include "Emu/RSX/Core/RSXContext.h"
#include "Emu/RSX/RSXThread.h"

#include "D3D12RenderTargetSets.h"
#include "D3D12CommonSurface.h"
#include "D3D12PipelineState.h"
#include "d3dx12.h"
#include "D3D12MemoryHelpers.h"
#include "D3D12QueueSplitAudit.h"
#include "D3D12MSAA.h"
#include "D3D12FormatAlias.h"
#include "D3D12PostProcess.h"
#include "D3D12SMAA.h"
#include "D3D12HDR.h"
#include "D3D12TemporalCapture.h"
#include "D3D12MotionHistory.h"
#include "D3D12MotionCamera.h"
#include "D3D12MotionTargets.h"
#include "D3D12TemporalSplit.h"
#include "D3D12TemporalDepth.h"
#include "D3D12TemporalAA.h"
#include "D3D12MotionBlur.h"
#include "D3D12FidelityFX.h"
#include "D3D12FidelityFXRegistry.h"
#include "D3D12FidelityFXInputs.h"
#include "D3D12FidelityFXDispatch.h"
#include "D3D12FidelityFXOutput.h"
#include "D3D12TemporalJitter.h"
#include "D3D12TemporalJitterUpload.h"
#include <future>
#include <optional>
#include <deque>
#include <unordered_set>
#include <shared_mutex>
#include "D3D12CpuAccess.h"
#include "util/uwp_performance_policy.h"


// Experimental current-RSX backend. See PORTING.md for tested capabilities,
// sample-pattern differences and remaining implicit surface-coherence limits.

/**
 * Structure used to load/unload D3D12 lib.
 */
struct D3D12DLLManagement
{
	D3D12DLLManagement();
	~D3D12DLLManagement();
};

namespace d3d12
{
	struct masked_clear_cache;

	struct vertex_context
	{
		ComPtr<ID3D12Resource> scratch; // DEFAULT copy path, owned by this RSX context
		ComPtr<ID3D12Resource> bound; // snapshot of scratch or one upload-ring generation
		std::array<s32, 32> layout{};
		u32 index_offset = 0;
		u32 range_base = 0;
		D3D12_INDEX_BUFFER_VIEW index_view{};
		D3D12_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
	};

	struct context_resources final : rsx::context_resources
	{
		vertex_context vertex;
		data_cache textures;
		rsx::render_targets surfaces;
	};
}
class D3D12GSRender : public rsx::render_backend, public rsx::reports::occlusion_query_provider
{
    std::shared_ptr<d3d12::ui::session> m_native_ui = d3d12::ui::create();
private:
	/** D3D12 structures.
	 * Note: they should be declared in reverse order of destruction
	 */
	D3D12DLLManagement m_d3d12_lib;
	ComPtr<ID3D12Device> m_device;
	ComPtr<ID3D12CommandQueue> m_command_queue;
	utils::uwp_performance_policy m_performance_policy;
	ComPtr<struct IDXGISwapChain3> m_swap_chain;
	u32 m_frame_index = 0;
	ComPtr<ID3D12Resource> m_backbuffer[2];
	ComPtr<ID3D12DescriptorHeap> m_backbuffer_descriptor_heap[2];

	ComPtr<ID3D12RootSignature> m_shared_root_signature;

	// TODO: Use a tree structure to parse more efficiently
	d3d12::guest_pages m_guest_pages;
	std::shared_mutex m_context_cache_mutex;
	std::unordered_map<rsx::context*, d3d12::context_resources*> m_context_caches;
	u32 m_next_texture_namespace = 0;
	bool invalidate_context_textures(u32 address, u32 length);
	void invalidate_context_surfaces(u32 address, u32 length);
	void collect_retired_surfaces(resource_storage& retiring_slot);
	void trim_context_textures(bool all_contexts);
	u64 texture_cache_owned_bytes();
	d3d12::sample_pipeline_cache m_sample_pipeline_cache;
	std::shared_ptr<d3d12::masked_clear_cache> m_masked_clear_cache;
	d3d12::sample_pattern m_active_sample_pattern = d3d12::sample_pattern::center;
	bool invalidate_address(u32 addr);
	std::mutex m_surface_invalidation_mutex;
	std::vector<std::pair<u32, u32>> m_surface_invalidations;
	std::vector<utils::address_range32> m_tile_texture_invalidations;
	static bool guard_linear_local_framebuffers();
	static bool guard_linear_main_framebuffers();
	static bool guarded_main_linear_color_enabled(rsx::framebuffer_creation_context operation);
	void apply_surface_invalidations();
	enum class surface_retirement_cause { tile_layout, main_io_mapping, local_backing, local_backing_unknown };
	void retire_clean_tile_surface_views(std::span<const utils::address_range32> ranges,
		surface_retirement_cause cause = surface_retirement_cause::tile_layout);
	void queue_tile_texture_invalidation(std::span<const utils::address_range32> ranges);
	using exclusive_attachment_seed = std::variant<d3d12::common_surface_traits::tiled_owner_seed,
		d3d12::common_surface_traits::local_depth_owner_seed, d3d12::common_surface_traits::local_color_owner_seed>;
	struct tiled_surface_watch
	{
		exclusive_attachment_seed seed;
		const auto* main_seed() const { return std::get_if<0>(&seed); }
		const auto* local_seed() const { return std::get_if<1>(&seed); }
		const auto* local_color_seed() const { return std::get_if<2>(&seed); }
		const d3d12::common_surface_traits::local_linear_owner_seed* local_linear_seed() const
		{
			if (const auto* depth = local_seed())
				return depth;
			return local_color_seed();
		}
		bool vm_envelope_overlaps(const utils::address_range32& lost) const
		{
			if (const auto* linear = local_linear_seed())
				return linear->plan.range.overlaps(lost);
			if (const auto* tiled = main_seed())
				if (const auto envelope = d3d12::tile_transfer_pin_range(tiled->plan))
					return envelope->address <= lost.end &&
						u64(envelope->address) + envelope->size > lost.start;
			return false;
		}
		const std::vector<d3d12::guest_pages::range>& physical_pages() const
		{
			return std::visit([](const auto& entry) -> const std::vector<d3d12::guest_pages::range>&
			{
				return entry.physical_pages;
			}, seed);
		}
		bool retire_after_vm_unmap = false;
		std::optional<rsx::surface_grid_rect> write_rect{};
		std::optional<d3d12::tiled_sample_writes> sample_writes{};
	};
	// Observation only: neither this record nor its VM revisions grant
	// publication authority. No pin or firmware lock survives capture.
	struct ordinary_surface_origin
	{
		rsx::framebuffer_memory_source source;
		utils::address_range32 range;
		u64 translation_revision;
		std::vector<u64> backing_revisions;

		bool local_backing_current(const rsx::fw_device_state& fw) const;
	};
	struct watched_surface
	{
		ComPtr<ID3D12Resource> resource;
		rsx::context* owner;
		d3d12::sample_pattern pattern;
		u32 address, pitch;
		rsx::surface_color_format color;
		rsx::surface_depth_format2 depth;
		bool is_depth, legacy_needs_writeback;
		std::shared_ptr<d3d12::common_surface> common;
		d3d12::guest_z24s8_writes pending_z24s8{true, 0xff}; // unknown provenance: both
		u8 pending_color = 0xf;
		bool merged_color_view = false;
		bool shared_writeback_pending = false;
		d3d12::guest_color_overlay pending_blit{}; // additional full-color authority, limited to this rectangle
		bool blit_view_stale = false; // a different GPU owner may supersede this native copy
		bool alias_stencil_reload_pending = false; // only the stencil subresource needs recovery
		std::shared_ptr<tiled_surface_watch> tiled;
		std::optional<ordinary_surface_origin> linear_origin{};


		bool needs_writeback() const
		{
			return common ? common->guest_needs_writeback() : legacy_needs_writeback;
		}

		void mark_gpu_write(d3d12::guest_z24s8_writes aspects, u8 color_mask)
		{
			if (!needs_writeback())
			{
				pending_z24s8 = aspects;
				pending_color = color_mask;
				if (common)
					common->record_gpu_use();
				else
					legacy_needs_writeback = true;
			}
			else
			{
				pending_color |= color_mask;
				pending_z24s8.depth |= aspects.depth;
				pending_z24s8.stencil_mask |= aspects.stencil_mask;
			}
		}

		// Blits advance the common tag even if already dirty. Without a
		// proved unscaled rectangle, keep the existing whole-view fallback.
		void mark_blit_write(d3d12::guest_color_overlay clip)
		{
			ensure(!pending_blit);
			if (!clip)
				pending_color = 0xf;
			else if (!needs_writeback())
				pending_color = 0;
			pending_blit = clip;
			if (common)
				common->record_gpu_use();
			else
				legacy_needs_writeback = true;
		}

		void mark_guest_current()
		{
			pending_blit = {};
			if (common)
				common->record_guest_visibility();
			else
				legacy_needs_writeback = false;
		}
	};
	struct surface_writeback_plan
	{
		d3d12::guest_draw_rows range{};
		rsx::surface_byte_authority mask{};
		d3d12::guest_draw_rows extra_blit{};
		bool clipped_blit = false;
		bool exact_z16 = false;
		bool exact_z24s8 = false;
		bool masked_msaa_z24 = false;
		bool exact_z24f_depth = false;
		bool exact_color = false;

		bool conflicts(const d3d12::guest_draw_rows& other, const rsx::surface_byte_authority& other_mask) const
		{
			return range.rows.conflicts_masked_bits(range.address, mask, other.rows, other.address, other_mask) ||
				(extra_blit.rows.valid() && extra_blit.rows.conflicts_masked_bits(extra_blit.address,
					d3d12::guest_lane_authority(1, 1), other.rows, other.address, other_mask));
		}

		bool conflicts(const surface_writeback_plan& other) const
		{
			return conflicts(other.range, other.mask) ||
				(other.extra_blit.rows.valid() && conflicts(other.extra_blit, d3d12::guest_lane_authority(1, 1)));
		}
	};
	surface_writeback_plan describe_surface_writeback(const watched_surface&) const;
	static bool can_publish_exact_single_sample(const watched_surface&, const surface_writeback_plan&);
	static auto writeback_bit_mask(const watched_surface& record, const surface_writeback_plan& plan, bool full_grid);
	static bool preserves_bound_writeback_view(const watched_surface& owner, const surface_writeback_plan& own,
		const watched_surface& incoming, const surface_writeback_plan& write);
	enum class exact_batch_scope { single_sample, retire_or_cpu, label_msaa_stencil };
	enum class float_zeta_reload_scope { staged_only, queued_cpu_baseline };
	static bool can_publish_in_exact_batch(const watched_surface&, const surface_writeback_plan&, exact_batch_scope);
	static bool can_compare_exact_writebacks(const watched_surface& first, const surface_writeback_plan& a,
		const watched_surface& second, const surface_writeback_plan& b, exact_batch_scope scope = exact_batch_scope::single_sample);
	void preflight_surface_retirement(std::span<const std::pair<u64, u32>> retiring, bool compare_staged_bits = false,
		exact_batch_scope scope = exact_batch_scope::single_sample) const;
	bool can_stage_exact_surface_batch(std::span<const std::pair<u64, u32>> publish,
		exact_batch_scope scope = exact_batch_scope::single_sample) const;
	struct exact_surface_disagreement
	{
		rsx::surface_bit_disagreement bits;
		u32 first_base = 0, second_base = 0;
	};
	bool publish_exact_surface_batch(std::span<const std::pair<u64, u32>> publish, std::span<watched_surface* const> reload = {},
		bool compare_staged_bits = false, std::span<const u64> stale_views = {}, exact_surface_disagreement* disagreement = nullptr,
		exact_batch_scope scope = exact_batch_scope::single_sample, const watched_surface* full_float_zeta = nullptr,
		float_zeta_reload_scope float_scope = float_zeta_reload_scope::staged_only);
	void require_exact_surface_batch(std::span<const std::pair<u64, u32>> publish,
		std::span<const u64> stale_views, const char* operation, exact_batch_scope scope = exact_batch_scope::single_sample,
		std::span<watched_surface* const> reload = {}, const watched_surface* full_float_zeta = nullptr,
		float_zeta_reload_scope float_scope = float_zeta_reload_scope::staged_only);
	void finish_guest_writeback(watched_surface& record, u32 rows, u64 downloaded, u64 copied);
	std::optional<std::vector<u64>> collect_stale_shared_views(std::span<const u64> group, std::span<const surface_writeback_plan> writes);
	void retire_stale_shared_views(std::span<const u64> keys);
	// Keep at most one DMA block for direct byte-compatible writeback.
	std::unique_ptr<d3d12::surface_dma_map> m_surface_dma;
	u32 m_surface_dma_base = UINT32_MAX;
	bool writeback_color_through_dma(const watched_surface&, D3D12_RESOURCE_STATES, u64& copied_bytes);
	std::unordered_map<u64, watched_surface> m_watched_surfaces;
	// Indexed under the same RSX exclusion as the ownership map. The
	// common range structure only narrows the candidates, it owns no GPU refs.
	rsx::ranged_map<u64, 0x400000> m_watched_surface_ranges;
	std::array<u64, 2> m_tiled_attachment_keys{}; // color, depth
	bool has_tiled_attachment() const { return m_tiled_attachment_keys[0] || m_tiled_attachment_keys[1]; }
	bool is_tiled_attachment_key(u64 key) const
	{
		return key && (key == m_tiled_attachment_keys[0] || key == m_tiled_attachment_keys[1]);
	}
	bool m_tiled_flush_inhibited = false;
	std::array<ID3D12Resource*, 2> tiled_attachment_images() const;
	struct tiled_attachment_request
	{
		ID3D12Resource* image;
		exclusive_attachment_seed seed;
		std::optional<rsx::surface_color_format> color;
	};
	bool arm_tiled_attachment_group(std::span<tiled_attachment_request> requests);
	bool arm_tiled_attachment_watch(ID3D12Resource* image,
		exclusive_attachment_seed seed, std::optional<rsx::surface_color_format> color);

	static u32 tiled_draw_texture_word(u8 raw_format, bool vertex = false);
	static bool tiled_texture_snapshots_enabled();
	std::vector<std::byte> snapshot_ordinary_main_tile_texture(const rsx::fragment_texture& texture, u32 address);
	bool tiled_draw_texture_gate(bool metadata_ready, bool mixed_local_depth = false) const;
	std::vector<std::byte> snapshot_tiled_draw_main_texture(const rsx::fragment_texture& texture, u32 address);
	std::vector<std::byte> snapshot_tiled_draw_main_texture(const rsx::vertex_texture& texture, u32 address);
	template <typename Texture>
	std::vector<std::byte> snapshot_tiled_draw_main_texture_impl(const Texture& texture, u32 address);
	template <typename Texture>
	std::vector<std::byte> snapshot_tiled_draw_local_texture(const Texture& texture, u32 address, bool mixed_local_depth);
	bool should_defer_tiled_draw() const;
	std::optional<u8> eligible_tiled_color_slot(const rsx::surface_scaling_config_t& policy,
		rsx::framebuffer_creation_context operation) const;
	bool can_replace_cached_attachment_with_tiled(u32 address, ID3D12Resource* image, bool depth);
	void retire_clean_attachment_for_tiled(u32 address, ID3D12Resource* image, bool depth);
	bool prepare_tiled_color_target(u8 slot, const rsx::surface_scaling_config_t& policy);
	std::optional<u8> eligible_tiled_paired_msaa_guest_clear() const;
	bool try_clear_tiled_paired_msaa_guest(const D3D12_RECT& scissor);
	bool eligible_tiled_integer_msaa_guest_clear(u32 arg);
	bool try_clear_tiled_integer_msaa_guest(u32 arg, const D3D12_RECT& scissor);
	bool eligible_tiled_integer_depth(const rsx::surface_scaling_config_t& policy,
		rsx::framebuffer_creation_context operation) const;
	bool prepare_tiled_integer_depth_target(const rsx::surface_scaling_config_t& policy);
	std::optional<u8> eligible_tiled_color_depth_pair(const rsx::surface_scaling_config_t& policy,
		rsx::framebuffer_creation_context operation) const;
	bool prepare_tiled_color_depth_targets(u8 slot, const rsx::surface_scaling_config_t& policy);
	bool set_tiled_attachment_write_rect(D3D12_RECT& rect);
	bool flush_and_retire_tiled_attachment();
	bool retire_tiled_attachment(u64 key);
	bool has_pending_tiled_vm_unmap() const;
	bool invalidate_watched_attachment(const watched_surface&);
	void remove_watched_surface(u64 key);
	void retire_transient_color_views(rsx::render_targets&);
	bool m_lazy_context_surfaces = true;
	bool m_has_detached_dirty_surfaces = false; // only change this hint on the RSX thread
	d3d12::cpu_access_queue m_cpu_access_queue;
	struct clear_surface_writes { u8 color; d3d12::guest_z24s8_writes depth_stencil; };
	void watch_bound_surfaces(bool dirty = true, std::optional<clear_surface_writes> clear = {});
	void restore_bound_surfaces(std::span<const u64> preserved, u64 zeta_key = 0,
		d3d12::zeta_restore_planes planes = d3d12::zeta_restore_planes::all, u64 exact_integer_zeta_key = 0,
		bool upcoming_clear = false);
	std::vector<u64> m_pending_clear_loads;
	u64 m_clear_loads_avoided=0;
	void merge_byte_disjoint_color_aliases(const D3D12_RECT& scissor);
	void refresh_merged_guest_views(std::span<const u64>, u64 zeta_key = 0,
		d3d12::zeta_restore_planes planes = d3d12::zeta_restore_planes::all);
	void clear_shared_guest_color(const D3D12_RECT&);
	void process_surface_requests();
	void synchronize_surface_memory(u32 address, u32 length, bool write, u64 only_key = 0, bool queued_cpu = false);
	void retire_context_surfaces(const rsx::context* owner);
	void synchronize_surface_reads(u32 address, u32 length);
	bool request_surface_memory(u32 address, u32 length, bool write, bool lease = false);

    struct cached_blit_view
    {
        ID3D12Resource* image = nullptr;
        u32 x = 0, y = 0;
        bool publish_clip_now = false;
        bool stale_outside_read = false;
        std::vector<u64> stale_views;
    };
    cached_blit_view resolve_cached_blit_view(u32 address, u32 pitch, u8 bpp, u32 x, u32 y,
        u32 width, u32 height, bool subregion, bool read_only, bool allow_partial_aliases = false,
        ID3D12Resource* allowed_self_destination = nullptr) const;
    std::array<cached_blit_view, 2> resolve_cached_blit(const rsx::blit_src_info&, const rsx::blit_dst_info&,
        u64* stale_source = nullptr);
    bool native_view_is_stale(ID3D12Resource* image) const;
    void note_blit_view_stale(u64 key);
	struct prepared_bound_alias_reload
	{
		d3d12::prepared_color_reload color;
		ComPtr<ID3D12Resource> zeta_destination, zeta_upload;
		d3d12::zeta_restore_planes zeta_planes = d3d12::zeta_restore_planes::all;
		explicit operator bool() const { return color.upload.Get() || zeta_upload.Get(); }
	};
	d3d12::raw_zeta_restore_plan plan_bound_zeta_reload(const watched_surface& record) const;
	prepared_bound_alias_reload reserve_bound_alias_reload(const watched_surface& record, UINT64& budget,
		bool full_float_zeta = false);
	void reload_bound_alias_view(watched_surface& record, const prepared_bound_alias_reload& prepared);
    void reconcile_unbound_stale_blit_view(u64 key, bool sampled_conflict = false);
    std::vector<u64> sampled_2d_reconciliation_candidates();
    static rsx::surface_row_span watched_grid(const watched_surface& surface);
	bool can_reload_bound_color_view(const watched_surface& record) const;
    static bool matching_linear_texture_format(const watched_surface& surface, u32 texture_format);
    bool native_texture_read_conflicts(u64 source_key, u32 address, rsx::surface_row_span rows);
    template <typename Texture> static u32 linear_2d_guest_span(const Texture& texture, u32 address, bool allow_depth_words = false,
		bool allow_main_cross_page = false);
    template <typename Texture> bool verify_linear_2d_guest_layout(const Texture& texture, u32 address, u32 bytes, bool defer_local_tile_check = false);
    d3d12::blit_pipelines m_blit_pipelines;
    d3d12::query_pool m_query_pool;
    struct query_group { std::vector<d3d12::query_pool::ticket> samples; bool complete=false; u32 result=0; };
    std::unordered_map<u64,query_group> m_queries;
    rsx::reports::occlusion_query_info* m_active_query=nullptr;
    static u64 query_key(const rsx::reports::occlusion_query_info* q) { return (u64(q->ctx_id)<<32)|q->slot_index; }
	PipelineStateObjectCache m_pso_cache;
	std::tuple<ComPtr<ID3D12PipelineState>, size_t, size_t> m_current_pso;
	D3D12PipelineProperties m_current_pipeline_properties{};
	const Shader* m_current_vertex_shader = nullptr;
	const Shader* m_current_fragment_shader = nullptr;

	std::array<float,4> m_current_blend_factor{1,1,1,1};

	d3d12::context_resources& context_state() const
	{
		ensure(m_ctx && m_ctx->resources);
		return static_cast<d3d12::context_resources&>(*m_ctx->resources);
	}
	d3d12::vertex_context& vertex_state() const { return context_state().vertex; }
	data_cache& texture_cache() const { return context_state().textures; }
	rsx::render_targets& surface_cache() const { return context_state().surfaces; }
	void emit_draw();
	void dump_diagnostic_targets();
	void reclaim_batch_capacity();

	struct
	{
		size_t draw_calls_duration;
		size_t draw_calls_count;
		size_t prepare_rtt_duration;
		size_t vertex_index_duration;
		size_t vertex_upload_duration;
		size_t texture_upload_duration;
		size_t texture_upload_bytes;
		size_t buffer_upload_size;
		size_t program_load_duration;
		size_t constants_duration;
		size_t texture_duration;
		size_t flip_duration;
	} m_timers;

	void reset_timer();

	struct shader
	{
		ID3D12PipelineState *pso;
		ID3D12RootSignature *root_signature;
		ID3D12Resource *vertex_buffer;
		ID3D12DescriptorHeap *texture_descriptor_heap;
		ID3D12DescriptorHeap *sampler_descriptor_heap;
		void init(ID3D12Device *device, ID3D12CommandQueue *gfx_command_queue);
		void release();
	};

	/**
	 * Stores data related to the scaling pass that turns internal
	 * render targets into presented buffers.
	 */
	shader m_output_scaling_pass;

	std::uint64_t m_submission_epoch = 0;
    std::uint64_t m_label_completed_epoch = 0;
	std::unique_ptr<d3d12::barriers::queue_split_audit> m_split_audit;
	resource_storage m_per_frame_storage[2];
	resource_storage &get_current_resource_storage();
	resource_storage &get_non_current_resource_storage();

	// Textures, constants, index and vertex buffers storage
	d3d12_data_heap m_buffer_data;
	d3d12_data_heap m_readback_resources;

    bool m_direct_vertex_upload=false;
    bool m_alpha_blend_factor_supported=false;
    bool m_mixed_blend_warning_reported=false;
    d3d12::feedback_cache m_feedback_snapshots;
    d3d12::feedback_cache m_volume_aliases{32ull*1024*1024};
    ID3D12Resource* volume_alias_source(u32 address,u32 width,u32 height,u32 depth,u32 pitch);
    d3d12::format_alias_cache m_depth_aliases{32ull*1024*1024}, m_half_aliases{32ull*1024*1024};
	d3d12::alias_pipelines m_alias_pipelines;
	d3d12::spatial_pipelines m_spatial_pipelines;
	d3d12::smaa_pipelines m_smaa_pipelines;
	d3d12::hdr_pipelines m_hdr_pipelines;

	d3d12::temporal::motion_gpu_pipelines m_motion_gpu_pipelines;
	std::shared_ptr<d3d12::temporal::motion_targets> m_current_motion_targets;
    bool m_motion_target_failed = false;
    bool m_object_motion_enabled = false;
    std::unordered_map<ID3D12Resource*,std::shared_ptr<d3d12::temporal::motion_targets>> m_frame_motion_targets;
    std::unordered_set<ID3D12Resource*> m_incomplete_motion_targets;
    std::uint64_t m_frame_motion_bytes = 0;
    std::vector<u32> m_motion_emitted{0};
    std::unordered_map<ID3D12PipelineState*,std::pair<ComPtr<ID3D12PipelineState>,ComPtr<ID3D12PipelineState>>> m_motion_pipeline_cache;
    bool bind_motion_draw(unsigned slot, size_t draw_id);
    bool bind_depth_jitter_draw();
    std::unordered_map<ID3D12PipelineState*,std::pair<ComPtr<ID3D12PipelineState>,ComPtr<ID3D12PipelineState>>> m_depth_jitter_pipelines;

	d3d12::temporal::scene_capture m_scene_capture;
	std::unordered_map<u64,std::unique_ptr<Shader>> m_motion_shaders;
	size_t m_motion_shader_bytes = 0;
	bool m_motion_shader_limit_logged = false;
	void prepare_motion_shader(const Shader* original, bool vertex, bool alpha_blended=false, bool depth_jitter=false);
	d3d12::temporal::motion_history m_motion_history;
	d3d12::temporal::motion_camera_history m_motion_camera;
	double m_scene_start_time = 0;
	std::shared_ptr<const d3d12::temporal::motion_constants> m_pending_motion_constants;
	bool record_motion_draw(unsigned slot, unsigned mask);
    d3d12::temporal::depth_snapshot_cache m_temporal_depth_cache;
    std::shared_ptr<d3d12::temporal::depth_snapshot> m_current_temporal_depth;
    std::shared_ptr<d3d12::temporal::motion_targets> m_current_temporal_motion;
    std::optional<d3d12::command_segment> m_temporal_insertion;
    d3d12::temporal::taa_pipeline_cache m_taa_pipelines;
    d3d12::temporal::taa_history m_taa_history;
    std::shared_ptr<d3d12::temporal::taa_scene_pass> m_pending_taa;
    d3d12::temporal::taa_identity m_pending_taa_identity{};
    ComPtr<ID3D12Resource> m_taa_scene_owner;
    std::uint64_t m_taa_sequence=0;
    bool m_taa_enabled=false,m_fsr_requested=false,m_fsr_context_attempted=false;
    std::shared_ptr<d3d12::temporal::fidelityfx_context> m_fsr_context,m_last_fsr_context;
    d3d12::temporal::fidelityfx_size m_fsr_context_size{};
    std::uint64_t m_fsr_runtime_generation=UINT64_MAX,m_last_fsr_sequence=0;
    d3d12::temporal::fidelityfx_input_cache m_fsr_inputs_cache;
    d3d12::temporal::fidelityfx_output_cache m_fsr_output_cache;
    d3d12::temporal::fidelityfx_padding_cache m_fsr_padding_cache;
    std::shared_ptr<d3d12::temporal::fidelityfx_output_frame> m_pending_fsr;
    ComPtr<ID3D12Resource> m_fsr_scene_owner;
    std::string m_fsr_version="3.1.";
    double m_previous_temporal_start=0;
    float m_temporal_elapsed_ms=16.6667f;
    unsigned m_last_temporal_backend=0; // none/TAA/FSR, committed after queue submission

    d3d12::temporal::jitter_sequence m_jitter_sequence;
    std::array<float,2> m_previous_jitter{};
    std::vector<d3d12::temporal::jitter_draw> m_jitter_draws;
    std::vector<d3d12::temporal::jitter_upload_bank> m_jitter_banks;
    d3d12::temporal::jitter_upload_bank m_pending_jitter_bank;
    std::unique_ptr<d3d12::temporal::jitter_upload_patch> m_pending_jitter_patch;
    d3d12::temporal::taa_jitter m_pending_taa_jitter{};
    bool m_jitter_overflow=false;
    bool m_temporal_depth_failed = false;
    bool m_temporal_split_capture = false;
    bool m_temporal_prefix_tainted = false;
    std::uint64_t m_scene_submission_epoch = 0;
    std::vector<d3d12::temporal::copy_boundary> m_temporal_boundaries;
    std::optional<d3d12::temporal::copy_boundary> m_pending_temporal_boundary;
    void capture_temporal_boundary(bool indexed);
	bool m_scene_capture_enabled = false;
	void finish_scene_capture(ID3D12Resource* display, u32 width, u32 height);

	INT m_descriptor_stride_srv_cbv_uav;
	INT m_descriptor_stride_dsv;
	INT m_descriptor_stride_rtv;
	INT m_descriptor_stride_samplers;

	// Used to fill unused texture slot
	ID3D12Resource *m_dummy_texture = nullptr;

	// Currently used shader resources / samplers descriptor
	u32 m_current_transform_constants_buffer_descriptor_id;
	ComPtr<ID3D12DescriptorHeap> m_current_texture_descriptors;
	ComPtr<ID3D12DescriptorHeap> m_current_sampler_descriptors;
	ComPtr<ID3D12DescriptorHeap> m_current_vertex_texture_descriptors;
	ComPtr<ID3D12DescriptorHeap> m_current_vertex_sampler_descriptors;
	struct cpu_texture_binding
	{
		ComPtr<ID3D12Resource> resource;
		D3D12_SHADER_RESOURCE_VIEW_DESC view{};
		D3D12_SAMPLER_DESC sampler{};
		D3D12_CPU_DESCRIPTOR_HANDLE view_handle{}, sampler_handle{};
		bool view_valid=false, sampler_valid=false;
		// Core consumes RSX texture dirty bits before native descriptor upload.
		bool sampler_registers_dirty=true;
		u32 anisotropy_override=0;
		double lod_bias_override=0;
		bool strict_rendering=false;
	};
	std::array<cpu_texture_binding,20> m_cpu_texture_bindings{};
    d3d12::cpu_descriptor_cache m_cpu_descriptor_cache;
	void write_texture_binding(u32, ID3D12Resource*, const D3D12_SHADER_RESOURCE_VIEW_DESC&,
		const D3D12_SAMPLER_DESC&, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE);

public:
	
	D3D12GSRender(rsx::context* ctx, rsx::display_output* display);
	std::unique_ptr<rsx::context_resources> create_context_resources(rsx::context*) override;
	bool on_framebuffer_bound(const rsx::framebuffer_layout& layout) override;
	bool is_framebuffer_bound() const override { return m_targets_bound; }
	std::string logical_id() const override { return "D3D12"; }
	std::string configured_logical_id() const override { return "D3D12"; }
	bool try_tiled_image_copy(const rsx::blit_src_info& src, const rsx::blit_dst_info& dst) override;
    d3d12::memory_blit_cache m_memory_blit_cache;
    d3d12::deferred_blit_store m_deferred_blits{m_guest_pages};
    void publish_deferred_page(const d3d12::deferred_blit_page&,std::span<const std::byte>);
    void flush_deferred_blits();
    bool try_gpu_memory_blit(const rsx::blit_src_info&,const rsx::blit_dst_info&,bool,u32,u32) override;
    rsx::scaled_image_preflight preflight_scaled_image(const rsx::blit_src_info&, const rsx::blit_dst_info&, bool) override;
    bool scaled_image_from_memory(const rsx::blit_src_info&,const rsx::blit_dst_info&,bool) override;
    rsx::reports::occlusion_query_provider* occlusion_queries() override { return this; }
    void begin_occlusion_query(rsx::reports::occlusion_query_info*) override;
    void end_occlusion_query(rsx::reports::occlusion_query_info*) override;
    bool check_occlusion_query_status(rsx::reports::occlusion_query_info*) override;
    void get_occlusion_query_result(rsx::reports::occlusion_query_info*) override;
    void discard_occlusion_query(rsx::reports::occlusion_query_info*) override;
	bool resolve_sampler_state(rsx::flags32_t& invalidated_programs) override;
	void clear() override;
	void on_bind_context(rsx::context* ctx) override;
	void on_unbind_context(rsx::context* ctx) override;
	void on_release_context_resources(rsx::context* ctx) override;
	bool m_targets_dirty = true, m_targets_bound = false;
    rsx::surface_scaling_config_t m_resolution_policy{};
    ID3D12Resource* active_framebuffer() const
    {
        if (!m_ctx || !m_ctx->resources) return nullptr;
        for(const auto& target:surface_cache().m_bound_render_targets)if(target.second)return target.second;
        return surface_cache().m_bound_depth_stencil.second;
    }
	rsx::framebuffer_layout m_framebuffer_layout{};
	virtual ~D3D12GSRender();
	rsx::device_status check_device_status() const override;

private:
	void init_d2d_structures();
	void release_d2d_structures();

	void load_program();

	void set_rtt_and_ds(ID3D12GraphicsCommandList *command_list);

	/**
	 * Create vertex and index buffers (if needed) and set them to cmdlist.
	 * Non native primitive type are emulated by index buffers expansion.
	 * Returns whether the draw call is indexed or not and the vertex count to draw.
	*/
	std::tuple<bool, size_t, std::vector<D3D12_SHADER_RESOURCE_VIEW_DESC> > upload_and_set_vertex_index_data(ID3D12GraphicsCommandList *command_list);

	void upload_and_bind_scale_offset_matrix(size_t descriptor_index, u32 vertex_guest_snapshots);
	void upload_and_bind_vertex_shader_constants(size_t descriptor_index);
	D3D12_CONSTANT_BUFFER_VIEW_DESC upload_fragment_shader_constants();
	/**
	 * Fetch all textures recorded in the state in the render target cache and in the texture cache.
	 * If a texture is not cached, populate cmdlist with uploads command.
	 * Create necessary resource view/sampler descriptors in the per frame storage struct.
	 * If the count of enabled texture is below texture_count, fills with dummy texture and sampler.
	 */
	void upload_textures(ID3D12GraphicsCommandList *command_list, size_t texture_count, u32 guest_snapshots,
		std::span<const std::vector<std::byte>> tiled_draw_snapshots = {});
	void upload_vertex_textures(ID3D12GraphicsCommandList* command_list, u32 guest_snapshots,
		std::span<const std::vector<std::byte>> tiled_draw_snapshots = {});
	template <typename Texture>
	void upload_texture_bank(ID3D12GraphicsCommandList* command_list, size_t texture_count,
		Texture* textures, ID3D12DescriptorHeap* texture_descriptors, ID3D12DescriptorHeap* sampler_descriptors, u32 guest_snapshots,
		std::span<const std::vector<std::byte>> tiled_draw_snapshots = {});

	/**
	 * Creates render target if necessary.
	 * Populate cmdlist with render target state change (from RTT to generic read for previous rtt,
	 * from generic to rtt for rtt in cache).
	 */
	// True if target preparation changed native views since sampler decode.
	bool prepare_render_targets(ID3D12GraphicsCommandList *copycmdlist, bool reconcile_sampled = false,
		std::optional<rsx::framebuffer_creation_context> tiled_operation = {});

	/**
	 * Render D2D overlay if enabled on top of the backbuffer.
	 */
	void render_overlay();

	void clear_surface(u32 arg);

	/**
	 * Copy currently bound current target to the dma location affecting them.
	 * NOTE: We should also copy previously bound rtts.
	 */
	void copy_render_target_to_dma_location();

protected:
	void on_init() override;
	void on_shutdown() override;
	bool on_local_task(rsx::FIFO::state state) override;
	void on_pause_request() override;
	bool release_GCM_label(u32 type, u32 address, u32 value) override;
	void on_semaphore_acquire_wait() override;
	void write_barrier(u32 address, u32 range) override;
	bool begin_cpu_memory_access(u32 address, u32 length) override;
	void end_cpu_memory_access() noexcept override;
	void on_invalidate_memory_range(rsx::context* ctx, const utils::address_range32& range, rsx::invalidation_cause cause) override;
	rsx::flags32_t read_barrier(u32 address, u32 range, bool unconditional) override;
	bool end_draw() override;
	bool present_frame(const rsx::display_flip_info_t& info) override;

	bool on_access_violation(rsx::context* ctx, u32 address, bool is_writing) override;

	virtual std::pair<std::string, std::string> get_programs() const override;
	virtual void notify_tile_unbound(u32 tile, std::span<const utils::address_range32> ranges) override;
	virtual void notify_tile_bound(u32 tile, std::span<const utils::address_range32> ranges) override;
};
