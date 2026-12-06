#ifdef _MSC_VER
#include "stdafx.h"
#include "stdafx_d3d12.h"
#include "D3D12ShaderCache.h"
#include <memory>
extern pD3DCompile wrapD3DCompile;
namespace d3d12::shader_cache
{
namespace { std::unique_ptr<compile_pool> active; }
compile_pool& compiler()
{
    // Called only by the renderer owner, never by compile workers.
    if (!active) active = std::make_unique<compile_pool>(wrapD3DCompile, compile_pool::limits{});
    return *active;
}
void shutdown_compiler() noexcept { active.reset(); }
}
#endif
