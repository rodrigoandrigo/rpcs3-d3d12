#pragma once

// ID3D12PipelineLibrary wrapper, driver-PSO manifest and startup prebuild for
// the embedded experimental D3D12 renderer, transplanted from the ps3recomp
// RSX D3D12 backend (rsx_d3d12_backend.c pso_lib_* / pso_manifest_* /
// pso_prebuild_* / pso_index_* are the originals of this subsystem; the title
// index of ps3recomp is not applicable to RPCS3's architecture).
//
// Behavior kept from the ps3recomp backend:
//  - Pipelines are stored in an ID3D12PipelineLibrary under a 16-hex FNV key
//    over the root-signature hash, the zeroed-pointer description, shader
//    bytecode and input layout; Load is attempted before every Store because
//    storing a name the library already held made D3D12Core read past a
//    buffer in Serialize (observed by the backend's authors in 2026-10).
//  - A fixed-layout manifest record (pso_rec below, format-compatible with
//    the ps3recomp backend) keeps each pipeline's description and its two
//    shader blobs on disk, so a later startup can build pipelines ahead of
//    the first draw that needs them (pso_blobs/*.dxbc + pso_manifest.bin).
//  - Records are written by one background thread; a record lost to a crash
//    only costs that pipeline its head start (pso_library.n undercounts).
//  - At startup, below-normal threads build manifest records the library
//    does not have yet.
//  - Serialization is retried: Serialize can report different sizes when a
//    pipeline is stored between sizing and writing.
//
// Behavior adapted to RPCS3: file IO through RPCS3's fs layer under
// fs::get_cache_dir()/d3d12/; knobs come from g_cfg; the library is bound to
// the shared root signature of this renderer (pipelines built against any
// other root signature fall back to plain CreateGraphicsPipelineState).

#include "D3D12Utils.h"
#include <string>

namespace d3d12
{
	namespace pso
	{
		// Bind to the device and the renderer's shared root signature. The
		// serialized root-signature bytes participate in the PSO key so changed
		// signatures never load stale pipelines. Disabled initialization leaves the
		// module closed, without device queries, disk cache IO or workers.
		void init(ID3D12Device* device, ID3D12RootSignature* root_signature,
			const void* serialized_root_signature, usz size, bool enabled = true, bool single_cache = false);

		// Create or load a pipeline. desc->pRootSignature must be the registered
		// root signature; otherwise this degrades to a plain creation.
		HRESULT create_cached(ID3D12Device* device, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc,
			ComPtr<ID3D12PipelineState>& out);

		// Per-published-frame maintenance: starts the prebuild once the library
		// is open, saves the library in the background once creation bursts
		// settle. Returns nothing by design; call from a frame-boundary context.
		void tick();

		// Persist everything queued: drain the manifest record queue and save
		// the serialized library synchronously.
		void flush();

		// Stop background work and release device references at teardown.
		void shutdown(bool save = true) noexcept;

		// 16-hex wide name under which a desc is stored in the library.
		std::wstring library_name(u64 key);
	}
}
