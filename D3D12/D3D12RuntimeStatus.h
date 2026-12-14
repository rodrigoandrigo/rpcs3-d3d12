#pragma once
#include <array>
#include <mutex>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <sstream>
#include <string>
#include <iomanip>
namespace d3d12::runtime
{
inline std::uint64_t now_ms(){return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();}
enum class stage : unsigned { fxc, pipeline, draw, submit, readback, count };
inline constexpr const char* names[]{"shader_compile","pipeline_create","draw","submit","readback"};
struct counter {std::atomic<std::uint64_t> started{},completed{},active{},oldest{},maximum_ms{};};
inline std::array<counter,5> operations;
inline std::atomic<std::uint64_t> sampler_resolves{},sampler_state_updates{},sampler_state_reuses{},fragment_sampler_invalidations{},vertex_sampler_invalidations{};
inline std::atomic<std::uint64_t> blit_attempts{},blit_gpu_copies{},blit_gpu_scaled{},blit_cache_hits{},blit_cpu_fallbacks{},surface_readback_bytes{},occlusion_queries{},occlusion_segments{},occlusion_results{},occlusion_waits{},occlusion_readback_bytes{},occlusion_zero_results{};
inline std::atomic<bool> initialized{};
inline std::mutex command_trace_mutex;
inline std::string last_command_trace="{}",last_resource_trace="{}";
inline void publish_resource_trace(std::string trace){std::lock_guard lock(command_trace_mutex);last_resource_trace=std::move(trace);}
inline std::string resource_trace_json(){std::lock_guard lock(command_trace_mutex);return last_resource_trace;}
inline void publish_command_trace(std::string trace){std::lock_guard lock(command_trace_mutex);last_command_trace=std::move(trace);}
inline std::string command_trace_json(){std::lock_guard lock(command_trace_mutex);return last_command_trace;}
inline std::atomic<const char*> close_context{"none"};
inline std::atomic<unsigned> command_retired_lists{};
inline std::atomic<std::uint64_t> command_list_generation{},session_id{},report_sequence{};
inline std::atomic<std::uint64_t> native_ui_refreshes{},paused_present_skips{};
inline std::atomic<std::uint64_t> gpu_host_frames{},gpu_host_busy{},cpu_frame_readbacks{},screenshot_readbacks{},diagnostic_readbacks{},gpu_overlay_draws{};
inline std::atomic<unsigned> command_frame{},command_descriptors{},command_samplers{},command_segments{},attempted_width{},attempted_height{};
inline std::atomic<int> pso_cache_support{-1};
inline std::atomic<std::uint64_t> presented{},last_presented{};
inline std::atomic<std::uint64_t> produced{},received{},shown{},rejected{},last_produced{},last_received{},last_shown{},shader_hits{},shader_misses{},pso_hits{},pso_misses{};
inline std::atomic<unsigned> guest_width{},guest_height{},output_width{},output_height{},received_width{},received_height{},last_error{};
inline std::atomic<unsigned> native_removed_reason{},host_removed_reason{};
inline std::atomic<const char*> failure_source{"none"},last_operation{"idle"};
inline std::atomic<std::uint64_t> failure_at_ms{};
inline constexpr bool allow_driver_cache(bool xbox, bool requested) { return requested && !xbox; }
inline std::atomic<void(*)()> failure_writer{},session_writer{};
inline std::atomic<unsigned(*)(const char*)> native_probe{};
inline void failure(unsigned hr,unsigned native_reason,unsigned host_reason,const char* source)
{
 std::uint64_t expected=0;
 if(!failure_at_ms.compare_exchange_strong(expected,now_ms()))return; // Keep the first failure.
 last_error=hr;native_removed_reason=native_reason;host_removed_reason=host_reason;
 failure_source=source;
 if(auto writer=failure_writer.load())writer();
}
class operation
{
 counter& c;std::uint64_t start=now_ms();
public:
 explicit operation(stage s):c(operations[unsigned(s)]) {last_operation=names[unsigned(s)];++c.started;if(c.active.fetch_add(1)==0)c.oldest=start;}
 ~operation(){const auto elapsed=now_ms()-start;auto old=c.maximum_ms.load();while(old<elapsed&&!c.maximum_ms.compare_exchange_weak(old,elapsed)){};++c.completed;--c.active;}
 operation(const operation&)=delete;
};
inline void begin_session(){blit_attempts=0;blit_gpu_copies=0;blit_gpu_scaled=0;blit_cache_hits=0;blit_cpu_fallbacks=0;surface_readback_bytes=0;occlusion_queries=0;occlusion_segments=0;occlusion_results=0;occlusion_waits=0;occlusion_readback_bytes=0;occlusion_zero_results=0;sampler_resolves=0;sampler_state_updates=0;sampler_state_reuses=0;fragment_sampler_invalidations=0;vertex_sampler_invalidations=0;gpu_host_frames=0;gpu_host_busy=0;cpu_frame_readbacks=0;screenshot_readbacks=0;diagnostic_readbacks=0;gpu_overlay_draws=0;session_id=std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count();report_sequence=0;close_context="none";command_retired_lists=0;command_list_generation=0;publish_command_trace("{}");publish_resource_trace("{}");initialized=true;last_produced=0;last_received=0;last_shown=0;command_frame=0;command_descriptors=0;command_samplers=0;command_segments=0;attempted_width=0;attempted_height=0;pso_cache_support=-1;native_ui_refreshes=0;paused_present_skips=0;shader_hits=0;shader_misses=0;pso_hits=0;pso_misses=0;for(auto& c:operations){c.started=0;c.completed=0;c.active=0;c.oldest=0;c.maximum_ms=0;}produced=0;received=0;shown=0;presented=0;rejected=0;last_error=0;guest_width=0;guest_height=0;output_width=0;output_height=0;received_width=0;received_height=0;native_removed_reason=0;host_removed_reason=0;failure_at_ms=0;failure_source="none";last_operation="idle";if(auto writer=session_writer.load())writer();}
inline void published(unsigned gw,unsigned gh,unsigned ow,unsigned oh){guest_width=gw;guest_height=gh;output_width=ow;output_height=oh;++produced;last_produced=now_ms();}
inline void delivered(unsigned w,unsigned h){received_width=w;received_height=h;++received;last_received=now_ms();}
inline const char* diagnosis()
{
 if(last_error)return "graphics_error";
 if(operations[0].active)return "compiling_shaders";
 if(operations[1].active)return "creating_pipeline";
 if(rejected)return "host_rejected_frame_dimensions";
 if(operations[4].active&&now_ms()-operations[4].oldest>5000)return "gpu_readback_stalled";
 if(operations[2].active&&now_ms()-operations[2].oldest>5000)return "draw_stalled";
 if(!produced)return operations[2].active?"processing_draw_before_first_flip":"waiting_for_first_guest_flip";
 if(!received)return "waiting_for_gpu_readback";
 if(!shown)return "waiting_for_host_upload";
 if(!presented)return "waiting_for_host_presentation";
 if(now_ms()-last_produced>10000)return "waiting_for_next_guest_flip";
 return "presenting";
}
inline std::string json()
{
 std::ostringstream o;o<<"{\"pso_cache_support\":"<<pso_cache_support<<",\"diagnosis\":\""<<diagnosis()<<"\",\"produced\":"<<produced<<",\"received\":"<<received<<",\"shown\":"<<shown<<",\"presented\":"<<presented<<",\"rejected\":"<<rejected<<",\"guest_width\":"<<guest_width<<",\"guest_height\":"<<guest_height<<",\"output_width\":"<<output_width<<",\"output_height\":"<<output_height<<",\"received_width\":"<<received_width<<",\"received_height\":"<<received_height<<",\"last_hresult\":"<<last_error<<",\"shader_hits\":"<<shader_hits<<",\"shader_misses\":"<<shader_misses<<",\"pso_hits\":"<<pso_hits<<",\"pso_misses\":"<<pso_misses<<",\"operations\":{";
 for(unsigned i=0;i<5;++i){auto& c=operations[i];if(i)o<<',';o<<'"'<<names[i]<<"\":{\"started\":"<<c.started<<",\"completed\":"<<c.completed<<",\"active\":"<<c.active<<",\"active_ms\":"<<(c.active?now_ms()-c.oldest:0)<<",\"maximum_ms\":"<<c.maximum_ms<<'}';}
 o<<"},\"close_context\":"<<std::quoted(close_context.load())<<",\"command_trace\":"<<command_trace_json()<<",\"resource_trace\":"<<resource_trace_json()<<",\"command_list_generation\":"<<command_list_generation<<",\"command_retired_lists\":"<<command_retired_lists<<",\"native_ui_refreshes\":"<<native_ui_refreshes<<",\"paused_present_skips\":"<<paused_present_skips<<",\"command_frame\":"<<command_frame<<",\"command_descriptors\":"<<command_descriptors<<",\"command_samplers\":"<<command_samplers<<",\"command_segments\":"<<command_segments<<",\"attempted_width\":"<<attempted_width<<",\"attempted_height\":"<<attempted_height<<",\"native_removed_reason\":"<<native_removed_reason<<",\"host_removed_reason\":"<<host_removed_reason<<",\"failure_at_ms\":"<<failure_at_ms<<",\"failure_source\":"<<std::quoted(failure_source.load())<<",\"last_operation\":"<<std::quoted(last_operation.load())<<'}';std::string result=o.str();result.pop_back();std::ostringstream transport;
 transport<<",\"blit_attempts\":"<<blit_attempts<<",\"blit_gpu_copies\":"<<blit_gpu_copies<<",\"blit_gpu_scaled\":"<<blit_gpu_scaled<<",\"blit_cache_hits\":"<<blit_cache_hits<<",\"blit_cpu_fallbacks\":"<<blit_cpu_fallbacks<<",\"surface_readback_bytes\":"<<surface_readback_bytes<<",\"occlusion_queries\":"<<occlusion_queries<<",\"occlusion_segments\":"<<occlusion_segments<<",\"occlusion_results\":"<<occlusion_results<<",\"occlusion_waits\":"<<occlusion_waits<<",\"occlusion_readback_bytes\":"<<occlusion_readback_bytes<<",\"occlusion_zero_results\":"<<occlusion_zero_results<<",\"sampler_resolves\":"<<sampler_resolves<<",\"sampler_state_updates\":"<<sampler_state_updates<<",\"sampler_state_reuses\":"<<sampler_state_reuses<<",\"fragment_sampler_invalidations\":"<<fragment_sampler_invalidations<<",\"vertex_sampler_invalidations\":"<<vertex_sampler_invalidations<<",\"gpu_host_frames\":"<<gpu_host_frames<<",\"gpu_host_busy\":"<<gpu_host_busy<<",\"cpu_frame_readbacks\":"<<cpu_frame_readbacks<<",\"screenshot_readbacks\":"<<screenshot_readbacks<<",\"diagnostic_readbacks\":"<<diagnostic_readbacks<<",\"gpu_overlay_draws\":"<<gpu_overlay_draws<<'}';return result+transport.str();
}
inline std::string report(const std::string& title,unsigned ppu_done,unsigned ppu_total,unsigned emu_state=0,bool paused=false)
{
 std::ostringstream o;o<<"{\"schema\":2,\"title_id\":"<<std::quoted(title)<<",\"session_id\":"<<session_id<<",\"sequence\":"<<++report_sequence<<",\"written_at_ms\":"<<now_ms()<<",\"ppu_done\":"<<ppu_done<<",\"ppu_total\":"<<ppu_total<<",\"emulation_state\":"<<emu_state<<",\"emulation_paused\":"<<(paused?"true":"false")<<",\"graphics\":"<<json()<<'}';return o.str();
}
}
