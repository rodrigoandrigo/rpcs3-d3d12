#pragma once
#include <array>
#include <windows.h>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <string>
namespace d3d12::profile
{
enum stage {draw,texture_bank,texture_lookup,texture_alias,texture_view,texture_sampler,texture_binding,texture_upload,vertex_upload,coherence,queue_wait,frame_wait,close,feedback_color,feedback_depth,format_conversion,msaa_expand,surface_download,depth_pack,stage_count};
inline constexpr const char* names[]{"draw","texture_bank","texture_lookup","texture_alias","texture_view","texture_sampler","texture_binding","texture_upload","vertex_upload","coherence","queue_wait","frame_wait","close","feedback_color","feedback_depth","format_conversion","msaa_expand","surface_download","depth_pack"};
inline bool enabled(){static const bool yes=[] {const char* root=std::getenv("RPCS3_XBOX_TEST_ROOT");return root&&std::ifstream(std::string(root)+"/profile-renderer").good();}();return yes;}
struct counter{unsigned long long ns=0,calls=0;};
inline thread_local std::array<counter,stage_count> counters{};
inline thread_local unsigned long long vertex_bytes=0,vertex_avoided=0,vertex_compacted=0;
inline void vertex_upload_stats(uint64_t bytes,uint64_t avoided,bool compacted){vertex_bytes+=bytes;vertex_avoided+=avoided;vertex_compacted+=compacted;}
class scope
{
 stage id;bool active;std::chrono::steady_clock::time_point start;
public:
 explicit scope(stage value):id(value),active(enabled()){if(active)start=std::chrono::steady_clock::now();}
 ~scope(){if(active){auto& c=counters[id];c.ns+=std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-start).count();++c.calls;}}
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
