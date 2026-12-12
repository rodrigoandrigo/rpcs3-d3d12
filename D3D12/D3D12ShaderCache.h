#pragma once

// FXC (D3DCompile) disk cache and cache read-ahead, transplanted from the
// ps3recomp RSX D3D12 backend (3rdparty/x1/ps3recomp-master/libs/video,
// rsx_d3d12_backend.c shader_cache_* / shader_cache_warm) into the embedded
// experimental D3D12 renderer. See PORTING.md and PSO-DRED-INTEGRATION.md.
//
// Behavior kept from the ps3recomp backend:
//  - One DXBC file per (source, entry, profile, flags) tuple under
//    <rpcs3 cache>/d3d12/fxc/<profile>_<16-hex FNV-1a-64>.dxbc, written
//    through a temporary name + rename so a crash never leaves a half-written
//    file under the real name.
//  - Optional .hlsl source kept beside each entry for differential debugging.
//  - Background read-ahead of the whole cache on background threads at the
//    default compile flags priority, because Windows Defender scans a file
//    the first time it is opened after it was written (about 3 ms for one of
//    these against 0.07 ms after the scan is remembered across runs).
//
// Behavior adapted to RPCS3: cache under fs::get_cache_dir() instead of a
// directory beside the executable; knobs come from g_cfg (no environment
// variables in UWP) and fopen/fwrite go through RPCS3's fs layer.

#include "D3D12Utils.h"
#include <string>
#include "D3D12CompilePool.h"

namespace d3d12
{
	// FNV-1a 64-bit over raw bytes (same constants as the ps3recomp backend's
	// fnv_bytes): shared by the shader cache and the PSO pipeline library keys.
	u64 fnv64(const void* data, usz size, u64 seed = 14695981039346656037ull);

	namespace shader_cache
	{
		// Cache root. Lazily created; never fails (compile simply misses then).
		const std::string& cache_dir();

		// Shader::Compile replacement. Signature mirrors D3DCompile; returns the
		// same HRESULT. A compile failure also invalidates a stale cache entry.
		// loaded_from_disk distinguishes recovery candidates. force_recompile
		// discards/bypasses disk data and compiles the original source/flags.
		// defer_on_miss probes without compiling (E_PENDING). supplied_bytecode
		// finalizes an owner-submitted worker result, without compiling or loading.
		HRESULT compile_cached(const void* src, usz src_size, const char* source_name,
			D3D_SHADER_MACRO* defines, ID3DInclude* include, const char* entry,
			const char* profile, UINT flags1, UINT flags2, ID3DBlob** out,
			ID3DBlob** errors, bool* loaded_from_disk = nullptr, bool force_recompile = false,
			bool defer_on_miss = false, ID3DBlob* supplied_bytecode = nullptr);

		// Background read-ahead of fxc/*.dxbc (below-normal priority). Meant for
		// early renderer init; cheap when there is nothing to read.
		void warm_readahead();
        std::pair<u32,u32> warm_progress();
		compile_pool& compiler();
		void shutdown_compiler() noexcept;

		// Stop read-ahead workers at renderer teardown.
		void shutdown() noexcept;
	}
}
