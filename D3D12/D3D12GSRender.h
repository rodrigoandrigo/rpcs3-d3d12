#include "D3D12FeedbackCache.h"
#pragma once

#include "D3D12Utils.h"
#include "D3D12SamplerBank.h"
#include "D3D12NativeUI.h"
#include "D3D12Queries.h"
#include "D3D12Blit.h"
#include "Emu/Memory/vm.h"
#include "Emu/System.h"
#include "Emu/RSX/Core/RSXRenderBackend.h"
#include "Emu/RSX/Core/RSXContext.h"
#include "Emu/RSX/RSXThread.h"

#include "D3D12RenderTargetSets.h"
#include "D3D12PipelineState.h"
#include "d3dx12.h"
#include "D3D12MemoryHelpers.h"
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
#include <deque>
#include <unordered_set>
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

namespace d3d12 {struct masked_clear_cache;}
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
	data_cache m_texture_cache;
	d3d12::sample_pipeline_cache m_sample_pipeline_cache;
	std::shared_ptr<d3d12::masked_clear_cache> m_masked_clear_cache;
	d3d12::sample_pattern m_active_sample_pattern = d3d12::sample_pattern::center;
	bool invalidate_address(u32 addr);
	std::mutex m_surface_invalidation_mutex;
	std::vector<std::pair<u32, u32>> m_surface_invalidations;
	void apply_surface_invalidations();
	struct watched_surface
	{
		ComPtr<ID3D12Resource> resource;
		u32 address, pitch;
		rsx::surface_color_format color;
		rsx::surface_depth_format2 depth;
		bool is_depth, dirty;
	};
	std::unordered_map<u64, watched_surface> m_watched_surfaces;
	d3d12::cpu_access_queue m_cpu_access_queue;
	void watch_bound_surfaces(bool dirty = true, bool force_dirty = false);
	void restore_bound_surfaces(std::span<const u64> preserved);
	void process_surface_requests();
	void synchronize_surface_memory(u32 address, u32 length, bool write);
	bool request_surface_memory(u32 address, u32 length, bool write, bool lease = false);

    bool can_blit_cached(const rsx::blit_src_info&,const rsx::blit_dst_info&,bool) const;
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
	std::array<s32, 32> m_vertex_layout_state{};
	u32 m_vertex_index_offset = 0;
    u32 m_vertex_range_base = 0;
	D3D12_INDEX_BUFFER_VIEW m_current_index_view{};
	std::array<float,4> m_current_blend_factor{1,1,1,1};
	D3D12_PRIMITIVE_TOPOLOGY m_draw_topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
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
	resource_storage m_per_frame_storage[2];
	resource_storage &get_current_resource_storage();
	resource_storage &get_non_current_resource_storage();

	// Textures, constants, index and vertex buffers storage
	d3d12_data_heap m_buffer_data;
	d3d12_data_heap m_readback_resources;
	ComPtr<ID3D12Resource> m_vertex_buffer_data;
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
	rsx::render_targets m_rtts;

	INT m_descriptor_stride_srv_cbv_uav;
	INT m_descriptor_stride_dsv;
	INT m_descriptor_stride_rtv;
	INT m_descriptor_stride_samplers;

	// Used to fill unused texture slot
	ID3D12Resource *m_dummy_texture;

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
	std::unique_ptr<rsx::context_resources> create_context_resources(rsx::context*) override { return std::make_unique<rsx::context_resources>(); }
	bool on_framebuffer_bound(const rsx::framebuffer_layout& layout) override;
	bool is_framebuffer_bound() const override { return m_targets_bound; }
	std::string logical_id() const override { return "D3D12"; }
	std::string configured_logical_id() const override { return "D3D12"; }
    bool can_accelerate_scaled_image(const rsx::blit_src_info&,const rsx::blit_dst_info&,bool) override;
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
        for(const auto& target:m_rtts.m_bound_render_targets)if(target.second)return target.second;
        return m_rtts.m_bound_depth_stencil.second;
    }
	rsx::framebuffer_layout m_framebuffer_layout{};
	virtual ~D3D12GSRender();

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

	void upload_and_bind_scale_offset_matrix(size_t descriptor_index);
	void upload_and_bind_vertex_shader_constants(size_t descriptor_index);
	D3D12_CONSTANT_BUFFER_VIEW_DESC upload_fragment_shader_constants();
	/**
	 * Fetch all textures recorded in the state in the render target cache and in the texture cache.
	 * If a texture is not cached, populate cmdlist with uploads command.
	 * Create necessary resource view/sampler descriptors in the per frame storage struct.
	 * If the count of enabled texture is below texture_count, fills with dummy texture and sampler.
	 */
	void upload_textures(ID3D12GraphicsCommandList *command_list, size_t texture_count);
	void upload_vertex_textures(ID3D12GraphicsCommandList* command_list);
	template <typename Texture>
	void upload_texture_bank(ID3D12GraphicsCommandList* command_list, size_t texture_count,
		Texture* textures, ID3D12DescriptorHeap* texture_descriptors, ID3D12DescriptorHeap* sampler_descriptors);

	/**
	 * Creates render target if necessary.
	 * Populate cmdlist with render target state change (from RTT to generic read for previous rtt,
	 * from generic to rtt for rtt in cache).
	 */
	void prepare_render_targets(ID3D12GraphicsCommandList *command_list);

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

	std::array<std::vector<std::byte>, 4> copy_render_targets_to_memory();
	std::array<std::vector<std::byte>, 2> copy_depth_stencil_buffer_to_memory();
	virtual std::pair<std::string, std::string> get_programs() const override;
	virtual void notify_tile_unbound(u32 tile) override;
};
