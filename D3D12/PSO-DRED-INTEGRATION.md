# Native D3D12 renderer — PSO pipeline library + HLSL disk cache + DRED

Transplant report. Scope, feature matrix, file formats, integration points and
deviations for the port of three subsystems of the ps3recomp RSX D3D12 backend
(`3rdparty/x1/ps3recomp-master/libs/video/rsx_d3d12_backend.c`) into the
embedded experimental native D3D12 renderer (`rpcs3/Emu/RSX/D3D12/`).

Everything is built with the experimental core:

```powershell
RPCS3-UWP\Build-Core.ps1 -ExperimentalD3D12
# option RPCS3_UWP_D3D12=ON globs rpcs3/Emu/RSX/D3D12/*.cpp automatically
```

---

## 1. What was ported

| Subsystem | ps3recomp original (lines) | Native files |
|---|---|---|
| FXC (D3DCompile) disk cache + cache read-ahead | `shader_cache_dir`, `shader_key`, `shader_cache_load`, `shader_cache_store`, `shader_compile_cached`, `shader_cache_warm` (~3970–4160) | `D3D12ShaderCache.h/.cpp` |
| Driver PSO pipeline library + disk manifest + startup prebuild | `pso_desc_key`, `pso_lib_*`, `pso_manifest_*`, `pso_prebuild_*`, `pso_rec` state block (~4150–4674 and beyond) | `D3D12PipelineLibrary.h/.cpp` |
| Device-removal diagnostics (DRED) | `dred_list`, `dred_report`, `check_device`, `removed_reason_text`, marker breadcrumbs (~2271–2400, 3227–3400) | `D3D12DRED.h/.cpp` |

Deliberately **not** ported: the whole-window backend, window thread, SDL
event loop, per-title pipeline index (`pso_index_*`, PS3's per-game title IDs
do not exist in RPCS3), debug-font/overlay drawing and the audio/video core —
RPCS3 has its own equivalents.

---

## 2. Feature matrix (parity claims)

| Feature | ps3recomp | Ported | Notes |
|---|---|---|---|
| Compile with disk cache (DXBC per program) | ✅ | ✅ | Same hit/miss/store logic; key extended (below) |
| DXBC container validation on load | ✅ magic + size@24 | ✅ magic + size@24 | Corrupt entries are ignored and recompiled |
| Store via temp name + rename | ✅ | ✅ | Never leaves half-written programs under the real name |
| `.hlsl` source kept beside programs | ✅ knob | ✅ knob | `g_cfg.video.log_programs` maps `PS3_SHADER_CACHE_HLSL` |
| Antivirus read-ahead at startup | ✅ 4 threads (`PS3_SHADER_CACHE_WARM`, default 4) | ✅ 4 threads | Fixed to the backend's default; no UWP env vars |
| ID3D12PipelineLibrary Load-before-Store | ✅ | ✅ | Load first under a lock because Storing an already-held name corrupted D3D12Core's next `Serialize` |
| PSO key: root-signature FNV → desc → shader bytes → input elements | ✅ | ✅ | Same FNV-1a-64 constants and pointer-zeroing |
| Serialize retry (3 attempts, restore pending store count) | ✅ | ✅ | |
| Library blob outlives the library | ✅ (`s_pso_lib_blob`) | ✅ (`lib_blob`) | Driver reads lazily from it |
| Disk manifest `pso_manifest.bin` muxed-in records | ✅ background writer | ✅ one writer thread | Load-before-store semantics kept |
| Shader blobs by content hash (`pso_blobs/*.dxbc`) | ✅ | ✅ | FNV-1a-64 file names |
| Torn-manifest tail cut off | ✅ | ✅ | |
| `pso_library.n` = rows the library file holds | ✅ undercounts | ✅ | After a crash between the two files only undercounts |
| Startup prebuild, cores/4 (1..4) threads, below-normal | ✅ (`PS3_PSO_PREBUILD=0`) | ✅ | Hard-coded on for now (no UWP knob) |
| Prebuild skips records already in the library | ✅ | ✅ | Loads instead of building them |
| Hash-verified prebuild (desc_key == record name) | ✅ | ✅ | Stale records are dropped, never loaded |
| Quiet-settle background save (120 presents or 256 stores) | ✅ | ✅ | |
| Failed save retried | ✅ | ✅ | |
| DRED settings via debug interface (breadcrumbs + page faults FORCED_ON) | ✅ | ✅ | `wrapD3D12GetDebugInterface` |
| Removal reason in text | ✅ `removed_reason_text` | ✅ | Same five HRESULTs |
| Breadcrumb dump around last completed op | ✅ | ✅ | DRED 1.2 first (with marker texts), 1.0 fallback |
| Page-fault allocation dump | ✅ | ✅ | |
| SetMarker breadcrumb with readable text | ✅ metadata-2 packed | ✅ | Same WinPixEventRuntime layout |
| Removal reported once | ✅ | ✅ | Renderer restart calls `reset()` |

---

## 3. Disk layout

Under `fs::get_cache_dir() + "d3d12/"`:

```
fxc/<profile>_<16-hex FNV-1a-64 of (schema, entry, profile, flags, defines, source)>.dxbc
fxc/<...>.hlsl                  (only with "Log shader programs" on)
pso_blobs/<16-hex FNV-1a-64 of shader bytes>.dxbc
pso_manifest.bin                fixed-size records, appended
pso_library.bin                 serialized ID3D12PipelineLibrary
pso_library.n                   decimal count of whole manifest rows covered by pso_library.bin
*.tmp                           transient, always renamed or removed
```

All writes go through RPCS3's `fs::` layer with temp-name + rename. A missing
or unwritable cache directory is a warning only; everything then just misses.

### `pso_rec` (record layout, identical to the original)

```c
u32 magic, size;          // 0x314F5350 "PSO1", sizeof(pso_rec)
u64 name,                 // pso_desc_key() at write time
    vs_hash, ps_hash;     // FNV-1a-64 of each shader blob
u32 vs_len, ps_len, nel, pad;
D3D12_GRAPHICS_PIPELINE_STATE_DESC desc;   // pointers zeroed
struct { char sem[16]; D3D12_INPUT_ELEMENT_DESC e; } el[16];
```

Guarded by `static_assert(offsetof(pso_rec, desc) == 48)` and
`offsetof(..., el) == 48 + sizeof(desc)`. A record whose semantic names exceed
15 characters is still stored (truncated) but its prebuild hash check fails, so
it is skipped rather than misloaded.

### PSO key (`pso_desc_key`)

1. `fnv64(root_hash)` — FNV-1a-64 of the serialized shared root signature
2. `fnv64(desc)` with `pRootSignature`, all shader bytecodes, stream-output
   pointers, input-element array pointer and `CachedPSO.pCachedBlob` zeroed
3. each of VS/PS/DS/HS/GS shader bytecode bytes
4. input elements: semantic-name bytes, then the element struct with the
   pointer zeroed

Same FNV-1a-64 constants as the backend (`14695981039346656037`, prime
`0x100000001b3`).

---

## 4. Integration points

| Site | Call |
|---|---|
| `D3D12PipelineState.h` `D3D12Traits::build_pipeline` | `d3d12::pso::create_cached(device, &desc, pso)` replaces the raw `CreateGraphicsPipelineState` |
| `D3D12PipelineState.cpp` `Shader::Compile` | `d3d12::shader_cache::compile_cached(...)` for `vs_5_0`/`ps_5_0` replaces raw `D3DCompile` |
| `D3D12GSRender` ctor, after `m_shared_root_signature` creation | `pso::init(device, signature, blob, size)`, `shader_cache::warm_readahead()`, `diagnostics::reset()`, `diagnostics::setup(device)` |
| `D3D12GSRender::flip` (after the skip-frame check) | `pso::tick()` (starts prebuild on first flip; background quiet-settle saves) and `diagnostics::check_device(device, "flip")` |
| `D3D12GSRender::emit_draw`, before `SetPipelineState` | `diagnostics::mark(list, "draw topo=%u texs=%u")` when debug output is on |
| `D3D12GSRender` dtor, after `wait_for_command_queue` | `pso::flush()`, `pso::shutdown()`, `shader_cache::shutdown()`, `diagnostics::reset()` — all with the device still alive |

Pipelines built against any root signature other than the registered one
(e.g. overlay passes, test shaders) bypass the library and use the plain
creation path, exactly like the backend's non-VP pipelines.
`shader_cache::cache_dir()` is the shared root and is created lazily by the
first compile.

---

## 5. Knob mapping

| ps3recomp (env var) | RPCS3 equivalent | Behavior |
|---|---|---|
| `PS3_SHADER_CACHE=0` (disable) | none | Always on; UWP has no environment. A separate config knob can be added if wanted |
| `PS3_SHADER_CACHE_HLSL=1` | `g_cfg.video.log_programs` | `.hlsl` beside each cached program |
| `PS3_SHADER_CACHE_WARM=<n>` (default 4) | none | Fixed at 4 readers |
| `PS3_PSO_LIBRARY=0` | none | Library always on |
| `PS3_PSO_PREBUILD=0` | none | Prebuild always starts on the first flip |
| `D3D12_DRED` / debug app | `g_cfg.video.debug_output` | Gates DRED setup, breadcrumbs and draw markers |

---

## 6. Concurrency and the Serialize hazard

* `lib_mutex` covers `LoadGraphicsPipeline`/`StorePipeline`. Every `Store`
  first `Load`s under the same lock: storing a name the library already held
  made D3D12Core's next `Serialize` read past a buffer (recorded against
  D3D12Core in 2026-10 by the ps3recomp authors), so store-again never happens.
* `GetSerializedSize` and `Serialize` now share `lib_mutex` with Load/Store.
  Manifest counts are snapshotted under `man_mutex` first. The retry loop still
  restores pending stores after a failed save.
* Saves can never overlap: `tick()` uses `lib_saving`, and `flush()`/`shutdown()`
  spin on `lib_saving` before their synchronous save.
* Prebuild workers take a device token (`prebuild_device_token`) before
  `CreateGraphicsPipelineState`. Prebuild/save workers are now joinable;
  teardown stops and joins them before releasing manifest/device state. The
  former two-second timeout did not establish worker completion and was removed.
* Manifest teardown notifies its condition variable before joining an idle
  writer. Append uses write/create/append flags. A rejected driver blob no longer
  imports its saved manifest count, and the library is released before its blob.
* Manifest appends: one writer thread; after `stopping`, `manifest_add` writes
  synchronously so a late pipeline still persists.

---

## 7. Build / test status

* Build validation: `RPCS3-UWP\Build-Core.ps1 -ExperimentalD3D12`
  (see the tail of this section for the result).
* Verified against Windows SDK 10.0.26100 headers: DRED interface shapes
  (`ID3D12DeviceRemovedExtendedData`, `...1`, `...Settings`),
  `D3D12_AUTO_BREADCRUMB_OP` indices, `D3D12_DRED_PAGE_FAULT_OUTPUT`,
  `D3D12_DRED_ALLOCATION_NODE(1)`, `Fxc/D3DCreateBlob`.

<!-- BUILD_RESULT -->

## 8. Residual differences from the ps3recomp backend

1. **Key enrichment.** `shader_key` hashed only `(profile, 0xFF, source)`; the
   native key adds a schema word, entry point and compile flags so a flag
   change (e.g. debug-output shaders) cannot conflict with a cached entry.
   Same DXBC on-disk format on both sides.
2. **Bind-texture/overlay passes** in RPCS3 keep the plain-create path, unlike
   the backend where every path was library-managed — RPCS3's overlay PSOs do
   not use the shared root signature today.
3. **No per-title index.** The backend kept a command-line triggerable
   `pso_index_*` per title; RPCS3 builds straight from the manifest.
4. **Logs.** Backend used its own `LOG_*` wrappers; the port uses `rsx_log`
   (`notice`/`warning`/`error`/`always`), all prefixed `D3D12 pipeline`/`D3D12`
   and `[DRED]`.
5. **Metrics.** `s_perf_*` perf counters became the save-time log line
   (loads vs created); no perf knob exists in the experimental target.


## 2026-12-06 compilation reconciliation

The actual renderer-unit compile found and corrected missing COM IID arguments,
an out-of-scope manifest item type, an extra namespace close, the retired blob
function-pointer typedef and the current logger's always-visible call syntax.
Current SDK App-family compilation covers all 17 active D3D12 .cpp units and
produces a static archive. It uses this RSX snapshot with read-only surrounding
headers from the neighboring rpcs3-xbox checkout. It is not a final core DLL
link, runtime test of the whole renderer, installed frontend or Xbox evidence.
Use tests/Probe-RendererCompile.ps1; its source manifest hashes every copied RSX
source/header and its JSON result records partition, reference root and status.
The revised cache background lifecycle still requires its dedicated runtime
regression checks; unit compilation alone does not prove race-free persistence.


Pipeline-library runtime regression (2026-12-06): `Run-ReuseTests.ps1 -Targets
pipeline_library` passes against the native WARP library and filesystem. The
harness compiles the full production namespace body with a Win32 filesystem
adapter, tests four-record persistence/reload and a rejected blob, and joins
idle writer, prebuild and save workers across shutdown/reinitialization. This
is component evidence, not a complete emulator teardown or guest test.

## UWP pipeline-library opt-out (2026-12-09)

The host option is shared by native D3D12 and Vulkan/Dozen through
`Core/RSXUwpOptions.h`, independent of whether Vulkan is compiled. It defaults
to false. `LocalState/pso_library` opts in, while `no_pso_library` overrides it.
The native renderer passes that setting to `pso::init`. Disabled startup returns
before binding/querying the device, reading library/manifest files, calling
`CreatePipelineLibrary`, or starting prebuild/save workers. Existing session
state is shut down first when reinitializing. Direct `CreateGraphicsPipelineState`
continues to work through `create_cached` when the module is closed.

The standalone diagnostic marker `pso_library_check` exercises disabled init
with null device/root pointers and two real direct-creation sessions, including
maintenance and teardown. `scripts/diagnostics/native_pso_library.py` runs it
on private desktops with isolated local storage for default-off and explicit
no_pso_library precedence, checks clean process exit, and rejects generated
pipeline-library artifacts. This verifies the Windows component and host
option plumbing, not Xbox driver behavior or packaged UWP activation.
