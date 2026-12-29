#pragma once
#include <array>
#include "Emu/RSX/Core/RSXFrameProfile.h"
#include <windows.h>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <string>
namespace d3d12::profile
{
enum stage {draw,texture_bank,texture_lookup,texture_alias,texture_view,texture_sampler,texture_binding,texture_upload,vertex_upload,coherence,queue_wait,frame_wait,close,feedback_color,feedback_depth,format_conversion,msaa_expand,surface_download,depth_pack,draw_maintenance,draw_targets,draw_programs,draw_preflight,surface_collect,surface_publish,coherence_preflight,draw_bindings,stage_count};
inline constexpr const char* names[]{"draw","texture_bank","texture_lookup","texture_alias","texture_view","texture_sampler","texture_binding","texture_upload","vertex_upload","coherence","queue_wait","frame_wait","close","feedback_color","feedback_depth","format_conversion","msaa_expand","surface_download","depth_pack","draw_maintenance","draw_targets","draw_programs","draw_preflight","surface_collect","surface_publish","coherence_preflight","draw_bindings"};
inline bool enabled(){static const bool yes=[] {const char* root=std::getenv("RPCS3_XBOX_TEST_ROOT");return root&&std::ifstream(std::string(root)+"/profile-renderer").good();}();return yes;}
struct counter{unsigned long long ns=0,calls=0;};
inline thread_local std::array<counter,stage_count> counters{};
inline thread_local unsigned long long vertex_bytes=0,vertex_avoided=0,vertex_compacted=0;
inline void vertex_upload_stats(uint64_t bytes,uint64_t avoided,bool compacted){vertex_bytes+=bytes;vertex_avoided+=avoided;vertex_compacted+=compacted;}
inline rsx::frame_profile::metric common_metric(stage id)
{
 using metric = rsx::frame_profile::metric;
 switch (id)
 {
 case draw: return metric::d3d12_draw_path;
 case texture_bank: return metric::d3d12_texture_bank_path;
 case texture_upload: return metric::d3d12_texture_upload_path;
 case vertex_upload: return metric::d3d12_vertex_upload_path;
 case coherence: return metric::d3d12_coherence_path;
 case close: return metric::d3d12_list_close_path;
 case surface_download: return metric::d3d12_surface_download_path;
 case depth_pack: return metric::d3d12_depth_pack_path;
 default: return metric::count; // The original profiler still covers this scope.
 }
}

class scope
{
 stage m_id;
 bool m_legacy;
 rsx::frame_profile::metric m_metric;
 rsx::frame_profile::mode m_mode;
 std::chrono::steady_clock::time_point m_start{};
public:
 explicit scope(stage id)
  : m_id(id), m_legacy(enabled()), m_metric(common_metric(id)), m_mode(rsx::frame_profile::settings().collection)
 {
  if (m_legacy || (m_mode == rsx::frame_profile::mode::timed && m_metric != rsx::frame_profile::metric::count))
   m_start = std::chrono::steady_clock::now();
 }
 ~scope()
 {
  const bool common = m_mode != rsx::frame_profile::mode::off && m_metric != rsx::frame_profile::metric::count;
  if (!m_legacy && !common) return;
  const auto elapsed = m_legacy || m_mode == rsx::frame_profile::mode::timed
   ? std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - m_start).count() : 0;
  if (m_legacy)
  {
   auto& c = counters[m_id];
   c.ns += elapsed;
   ++c.calls;
  }
  if (common)
   rsx::frame_profile::observe(m_metric, 1, static_cast<u64>(elapsed));
 }
};
inline void download(unsigned address,unsigned length,unsigned format,unsigned width,unsigned height,bool depth)
{
 if(!enabled())return;
 static thread_local std::ofstream out=[] {std::ofstream f(std::string(std::getenv("RPCS3_XBOX_TEST_ROOT"))+"/renderer-downloads.csv");f<<"tick_ms,address,length,format,width,height,depth\n";return f;}();
 out<<GetTickCount64()<<','<<address<<','<<length<<','<<format<<','<<width<<','<<height<<','<<depth<<'\n';
}
inline void alias(unsigned address,unsigned format,unsigned dimension,unsigned width,unsigned height,unsigned mips,bool swizzled)
{
 if(!enabled())return;
 static thread_local std::ofstream out=[] {std::ofstream f(std::string(std::getenv("RPCS3_XBOX_TEST_ROOT"))+"/renderer-aliases.csv");f<<"tick_ms,address,format,dimension,width,height,mips,swizzled\n";return f;}();
 out<<GetTickCount64()<<','<<address<<','<<format<<','<<dimension<<','<<width<<','<<height<<','<<mips<<','<<swizzled<<'\n';
}
inline void frame()
{
 if(!enabled())return;
 static thread_local unsigned long long number=0;
 static thread_local std::ofstream file=[] {const char* root=std::getenv("RPCS3_XBOX_TEST_ROOT");std::ofstream out(std::string(root)+"/renderer-cpu.csv");out<<"frame,tick_ms";for(auto name:names)out<<','<<name<<"_us,"<<name<<"_calls";out<<",vertex_upload_bytes,vertex_prefix_bytes_avoided,vertex_compacted_draws\n";return out;}();
 file<<++number<<','<<GetTickCount64();for(const auto& c:counters)file<<','<<c.ns/1000.0<<','<<c.calls;file<<','<<vertex_bytes<<','<<vertex_avoided<<','<<vertex_compacted<<'\n';file.flush();counters={};vertex_bytes=vertex_avoided=vertex_compacted=0;
}
}
