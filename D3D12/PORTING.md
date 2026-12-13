# Embedded legacy D3D12 renderer

> Historical notes imported with the donor renderer. The host, build commands
> and test results below belong to that project. For this repository's current
> integration and verification scope, see [uwp/NATIVE_D3D12.md](../../../../uwp/NATIVE_D3D12.md).

The renderer was imported from rpcs3-0.0.7 (22 source/header files and 37
minidx12 helper files). It is now adapted sufficiently to compile and link
into the Qt-free WindowsStore DLL, but remains EXPERIMENTAL. A successful
build is not proof of complete RSX compatibility or game execution.

## Build and activation

Run RPCS3-UWP/Build-Core.ps1 -ExperimentalD3D12, then Build-Host.ps1 without
-FrontendOnly. MSVC runs in the configured MSYS/UCRT64 environment.
The CMake option RPCS3_UWP_D3D12 defaults OFF; the switch enables it.
The normal core build retains Null rendering and returns UNSUPPORTED_RENDERER
from the graphics attachment API.

After initialize completes, the connected frontend passes its ID3D12Device
and DIRECT ID3D12CommandQueue to rpcs3_core_attach_d3d12 while stopped.
An attached experimental build instantiates D3D12GSRender at boot; an
unattached build retains NullGSRender. The internal legacy renderer setting
is still normalized to Null: there is no new Qt/configuration renderer enum.

The renderer does not create or present an HWND swapchain. Each flip resolves
the current display buffer into a new immutable RGBA8 offscreen texture and
publishes it after submission on the host queue. CPU-backed display buffers
are uploaded with their guest pitch. rpcs3_core_acquire_d3d12_frame returns
an owning COM reference and serial. The frontend creates an SRV in the
current swapchain slot and retains BOTH the texture and descriptor until
that slot's GPU fence completes. It displays the frame in the RPCS3 video
ImGui window. Only the frontend owns CoreWindow, swapchain, resize and Present.
The retired D2D/D3D11On12 overlay source is excluded from the DLL build.

## Adapted code

- Vertex input uses the current GRAPH frontend's interleaved analysis,
  memory requirements, raw persistent/volatile streams and 32-word layout
  descriptors. HLSL decodes types, byte order, frequency divisors/modulo,
  missing components and indexed/immediate streams. Expanded legacy primitives
  retain an explicit 16-bit range guard. Current draw-clause passes execute
  their pipeline dependencies and call thread::end once.
- Both HLSL stages share a checked 1136-byte constant layout, in a 1280-byte
  CBV allocation. It contains the current 48-byte texture units and raw vertex
  metadata. Packed clip planes and current fog modes are adapted; texture
  alpha kill occurs at the texture instruction. Half packing now uses the
  actual SM5 f32tof16/f16tof32 intrinsics.
- Current RSX pipeline analysis and sampled-image descriptors replace removed
  legacy retrieval APIs. Pipeline cache ownership/callbacks, shader IDs,
  constant offsets, MRT/depth attachment formats and restart cut values are
  integrated. HRESULT handling no longer shadows an argument named hr.
- Render targets use current framebuffer layout/state flags and all four
  depth formats. Sparse/unbound attachments are skipped. Readback uses SDK
  GetCopyableFootprints, allocated staging resources, per-plane copies,
  fence completion and tight CPU rows, not guessed pitches.
- Color/depth guest writeback uses destination pitch, big-endian components,
  separate stencil and RSX e4m12/f24 conversions. Removed empty download
  stubs no longer report success with no data.
- Sampling a writable attachment creates a retained GPU snapshot. Surface
  SRVs use the actual physical resource format. Texture-cache lookups return
  owning snapshots instead of unlocked map pointers; mutation is locked and
  overlapping protection faults conservatively invalidate the whole cache.
- Current label-release callbacks flush/wait on the RSX worker before the
  common processor writes the guest semaphore; acquire waits submit pending
  work. Device-removal HRESULTs are checked during producer fence waits.

## Evidence (2026-09-30)

Test-Embedding.ps1 -CompileIntegration -CompileLegacyD3D12 completed successfully:

- C ABI header, asynchronous host-runtime, broker path and CNG/DRBG tests passed.
- All 16 restricted integration probes and all 12 imported D3D12 translation
  units compiled. The linked renderer uses 11 units, excluding the retired
  desktop overlay.
- Real D3DCompile/D3DReflect verified all 16 cbuffer variables, the raw vertex
  decoder's generated HLSL, and six packed clip planes.
- Streaming-copy guards/tails passed lengths 0..512 and all 16 alignments.
- Actual WARP GPU clears/copies/readback passed RGBA8, D16, D24S8, D32 and D32S8
  on 17x3 surfaces with padded rows. Depth and stencil were checked separately;
  Z16F e4m12 conversion was checked. Shared attachment/publication, acquired COM
  ownership and detach lifetime checks also passed.

The updated experimental Release x64 core linked at
build-uwp-msvc/core/bin/rpcs3-core.dll (21,391,872 bytes). The connected host
rebuilt its x64 MSIX (10,849,856 bytes). Both DLL copies have SHA256
463E4AB59D2865B1A78397C9721174052126A5926C9C18E96677BD2DFB1E44EA.
Audit-Uwp.ps1 reported STATIC_IMPORTS_PASS and zero findings. Logs:
build-uwp-msvc/core-d3d12-msaa-build.log, host-d3d12-msaa-build.log,
d3d12-textures-msaa-tests.log and d3d12-msaa-audit.log. The detailed
audit is uwp-audit.json. Surface-range regression checks include zero length,
exclusive endpoints, the 4GiB boundary, detachment and retained ownership.

## Remaining limitations and evidence boundaries

No installed AppContainer/frontend presentation, PS3 game, Xbox or WACK run
was performed. Native WARP component tests are NOT UWP/Xbox runtime evidence
and do not exercise the entire shader/decompiler/draw path with a guest program.

Vertex textures now have four dedicated vertex-stage SRV/sampler slots, shared
CPU uploads/cache and writable-attachment snapshots. TXL uses SampleLevel at
LOD zero, matching the current vertex decompiler contract. 1D/2D/3D/cube
declarations compile; the native GPU probe exercises 2D vertex-stage sampling.
Coordinate scaling includes unnormalized coordinates and surface dimensions.
Vertex samplers use s0-s3 with vertex visibility (SM5 only permits 16 sampler
registers per stage), independently of pixel-stage s0-s15.

Native 2x/4x surfaces, TEXTURE2DMS attachment views, sample-count/mask PSO keys,
alpha-to-coverage, per-sample color/depth/stencil extraction and presentation
color resolve are implemented. Sampling/readback expands samples to 2x1/2x2
grids rather than averaging them. Expansion PSOs are reused per device/format;
temporary descriptors/resources survive until their producer fence completes.
Supported sample counts/formats are checked, not silently reduced to 1x.
WARP tests cover all five formats above at both sample counts, distinct
per-sample color values, a real vertex-stage texture sample, cached expansion
pipelines and debug-layer error checks. Programmable diagonal, centered-square
and rotated-square candidate patterns now replace the quality-zero rasterizer
pattern. OPTIONS2/GraphicsCommandList1 support is required for MSAA; unsupported
devices fail explicitly instead of silently approximating the request. The
pattern is restored after command-list resets and single-sample helper passes,
and depth transitions/readback use the pattern under which depth was written.
WARP Tier 2 coverage probes check three vertical and three horizontal edge
thresholds against every programmed sample, including both four-sample patterns.
These tests prove the supplied D3D12 coordinates, NOT exact NV47/PS3 sample
positions/index order: the table remains a geometric candidate without an
independent PS3 fixture. Alpha-to-one, disabled-MSAA coverage behavior and
guest-game correctness are not validated or complete.

Programmable positions cannot be tested using EvaluateAttributeAtSample or
HLSL SamplePos: those results are undefined for custom positions in the
[D3D12 specification](https://microsoft.github.io/DirectX-Specs/d3d/ProgrammableSamplePositions.html).
Coverage probes use actual geometry instead. Shader interpolation equivalence
to RSX, including centroid priority, is not established by these probes.

Texture cache lookups no longer skip CPU invalidation when texture registers
are unchanged. Pitch, linear/swizzled layout and dimensionality participate
in cache compatibility; initial uploads protect memory before reading it.
Every prepared linear surface now has its own page watch, independently of
texture-cache protection. A shared page arbiter keeps the strongest overlapping
permission: removing a texture watch cannot expose a dirty GPU surface. GPU
writes make pages inaccessible; CPU read faults request renderer-thread
readback and downgrade pages to read-only. CPU write faults first preserve GPU
bytes, invalidate/retire the GPU surface, remove its watch and retry the CPU
instruction. The faulting CPU releases its VM lock; DMA-offloader faults expose
the existing recovery flag while waiting. Explicit read/write barriers use the
same synchronization. Unmapping retires watches/resources; restoring original
permissions does not grant write access to logically read-only VM pages.

New/replacement attachments import guest RAM before partial draws/clears.
The inverse MSAA pass restores individual color/depth/stencil samples; stencil
uses per-value replacement passes, not optional shader stencil-reference export.
Guest rows use framebuffer actual pitches and privileged writes preserve row
padding. Layout changes conservatively flush/discard old surfaces before import
to avoid unordered old/new aliases. This is correctness-first, not optimized.
Simultaneous overlapping attachments, swizzled rasters and tiled regions are
explicitly rejected rather than reading/writing them as linear data.

Native tests cover shared-page ownership and real NOACCESS/read-only CPU faults
with a worker and shared guest/privileged aliases. The latter uses a stand-in
readback, not RPCS3's VM dispatcher. Separate WARP tests round-trip distinct CPU
sample data through color, D16, D24S8, D32 and D32S8 at 2x/4x, including separate
stencil and custom-pattern depth transitions, without debug-layer errors.

Privileged CPU/SPU accesses now use scoped renderer-thread leases: GPU writes
are read back before access, cached textures/surfaces are invalidated for writes,
and drawing cannot resume until all granted leases end. Nested requests remain
serviceable while another lease is active. This covers RSX reservation guards
(including batched DMA), VM reservation/light atomic operations and SPU live
reservation comparisons. Guards precede reservation/VM locks; event comparisons
release their lease before waiting. Other backends retain their existing behavior.
Native queue tests exercise nested leases, cancellation, failed synchronization
and privileged-alias writes, but do not validate guest scheduling or performance.

Vulkan/OpenGL are the implementation reference for deferred fault readback and
VM temporary unlocking (VKGSRender.cpp/GLGSRender.cpp). Their shared shaders in
Program/MSAA use sample_index = x + y * sample_count.y; the supported 2x1/2x2
grids match D3D12 expansion/restoration. This confirms renderer convention, not
PS3 physical sample coordinates or hardware lane order. No PS3 capture or real
console is available for that independent comparison.

Fault handling also follows their memory-manager flush and ZCULL fallback:
unowned read/write faults must reach the report controller rather than being
rejected prematurely. Write synchronization invalidates texture-only ranges
as well as attachments, including renderer-local write barriers (not just
queued CPU requests). These paths compile; component tests do not establish
live ZCULL/report or game correctness.

This is still NOT complete CPU/GPU coherence. No running
guest has exercised the full fault/VM/offloader/teardown integration. Interior,
tiled and format-reinterpreted aliases, bit-preserving exceptional floating
depth values and exact PS3 sample fixtures remain incomplete/unverified.
Complete modern shader semantics, conditional/ZCULL rendering and full
primitive-barrier compatibility are also not validated or complete.
Upload/descriptor capacity handling and primitive expansion have since been
updated in the reuse checkpoint below; these are not claims of full current
RPCS3 renderer parity. Shared-frame lifetime is tested at component level,
not through an installed app. Do not describe this as a finished UWP emulator.


## ps3recomp reuse implementation checkpoint (2026-12-06)

The ongoing reuse work has implemented independent MRT write masks and blend
enables, including secondary-only blending. All blend slots have valid default
enums. Bound guest attachments are mapped to the packed host descriptor slots.
Logic operations take precedence over blend; D3D12 cannot combine logic ops
with independent blend state, so differing MRT masks with logic ops are explicitly
rejected pending shader emulation instead of silently applying target 0's mask.

Draw CBV/SRV heaps and sampler heaps now rotate on capacity exhaustion. Previous
heaps are retained in the owning resource_storage until wait_and_clean has
verified GPU completion. Rotation neither presents nor clears attachments.
Upload storage now starts at 16 MiB and grows by resource generations, with
previous GPU addresses retained through completion. Generation-tagged frame
markers cannot reclaim a newer ring. Vertex DEFAULT buffers grow on demand
instead of rejecting streams larger than 16 MiB. Allocation overflow and a
failed retention callback leave an existing resource intact.

Before a draw or clear, 64 MiB of cumulative uploads, four retired descriptor
heaps, or impending RTV/DSV exhaustion triggers submission and a checked queue
wait. Only then are allocators, descriptors and upload rings reset. This does
not publish or present a frame, clear surfaces, or release a guest semaphore.
Framebuffer descriptors and programmable sample state are restored for later
commands. The single-draw allocation itself can exceed the batch threshold;
the next draw/clear retires it. The threshold is a batch bound, not a hard
resident-memory budget.

Run `D3D12/tests/Run-ReuseTests.ps1` for standalone SDK component checks. The MRT
probe uses the production helper for real WARP drawing and pixel readback, with
seven mask cases and seven independent blend cases. Two negative controls
restore the historical behavior and must fail. The descriptor harness compiles
the exact production reserve method against a minimal storage owner and real
WARP heaps; it checks boundaries, 130 turnovers, retained heap ownership and
oversized requests. The streaming probe performs 100 real upload-to-DEFAULT-to-
readback copies across buffer growth, plus ring wrap, stale generation markers,
overflow and retention-failure tests. The batch probe compiles production
storage and drain methods with a minimal RSX owner; real queue copies complete
before storage is reused under all four capacity triggers. Its sample-position
hook is a stand-in; it does not verify MSAA state restoration or guest scheduling.
These checks do not compile the full renderer or exercise
RPCS3 guest integration. The surrounding RPCS3 core/build tree is not in this
source snapshot.

Texture and PSO uses now enter a deduplicated COM ownership registry for the
recording storage slot. Queue completion gates its release. The texture cache
tracks actual D3D12 allocation footprints (not texel estimates), touches entries
on lookup and evicts the least recently used entries toward 512 MiB before draws.
Eviction removes the matching page watch and stale protection records; overlapping
surface watches retain their stronger permissions. The GPU registry owns pending
uses independently, so eviction can drop cache ownership immediately. More than
512 MiB of resources pinned by one batch triggers a checked capacity drain before
the next draw/clear. These are cache/batch targets, not a hard total VRAM cap.

The lifetime test compiles the production cache methods, performs real WARP
copies submitted only after all cache ownership is evicted, and verifies their
bytes. It also checks deduplication, COM destruction at the release boundary,
LRU replacement/accounting, overflow, and shared-page protection removal. Its
page callback observes permissions without invoking RPCS3's VM dispatcher.

Shader compilation records disk provenance, original compile flags and source.
If PSO creation rejects disk-backed bytecode, the pipeline owner bypasses and
invalidates that disk entry, recompiles the same source/entry/profile/flags,
updates the shader bytecode and retries once through the existing pipeline
library. OOM and device removal/reset/hang do not trigger cache recovery.
Failed recompilation preserves the existing in-memory bytecode and reports
failure; there is no fallback guest shader substitution. Cache files now close
before replacement on a miss.

The recovery test compiles the production cache and Shader methods with an
in-memory fs adapter, real D3DCompile and WARP. Wrong-stage DXBC passes container
validation but is rejected by actual CreateGraphicsPipelineState; original-source
recovery repairs it and the repaired entry subsequently hits. It checks original
flags despite a later config change, retry bounds, OOM/device-loss/no-disk policy
and failed recompilation. This is not validation of RPCS3 filesystem integration.

FXC compilation now uses compile-only workers (1..8, processors minus one),
with at most 192 live jobs, 16 MiB of retained source/key strings and 32 MiB of
unclaimed compiled bytecode/diagnostics. Exact source, entry, profile, source
name and flags deduplicate pending requests without relying on a hash. These
limits do not bound FXC's temporary internal allocations or the renderer's
long-lived shader cache. A saturated queue compiles on the owner synchronously.

Shader::Compile probes the disk cache on the owner and enqueues a miss; VS and
FS jobs can overlap while decompilation/preparation proceeds. build_pipeline
calls FinishCompile on both shaders before reading their bytecode. Finalization
and disk writes remain on the owner; workers receive owned strings and a compiler
function only. Worker failures propagate compiler diagnostics, without replacing
a guest shader. Teardown cancels queued work, joins active workers and supports
creation of a fresh pool for a later renderer session.

The compile-pool test uses real FXC behind deterministic synchronization gates
to prove two simultaneous compilations, exact pending-job deduplication, separate
job/input/output limits, release of retained results, queued cancellation,
abandoned tickets and exception propagation. The production Shader/cache recovery
probe also passes with deferred compilation and owner-side finalization.

Format aliases now include single-sample D24S8 guest bytes sampled as ARGB8,
using raw depth/stencil plane copies and a compute reconstruction into canonical
RGBA8. Both typed and typeless D24 sources are supported; integer depth bits
are not converted through float. An RGBA8/BGRA8 attachment sampled as XY16F
is decoded into an RG32_FLOAT texture before native filtering. The conversion
accounts for both physical byte orders and preserves the local texture remap
contract. It is shared by pixel and vertex texture banks. No per-title HLSL
patch or special texture-unit number is used.

Each use creates a fresh immutable image, retaining source/plane resources,
compute descriptors and PSO through the producer fence. Compute pipelines are
cached per device/conversion. Graphics bindings are restored by the existing
draw setup after texture uploads. XY16F conversion runs after the existing
MSAA sample expansion; raw D24 reinterpretation explicitly requires 1x. Other
depth formats keep their previous sampling path. Interior aliases, differing
pitches, tiled layouts, mip chains/cubes, reverse reinterpretations and exact
NaN payload preservation are not supplied by this port.

The format-alias test uses WARP with the debug layer: typed/typeless depth and
stencil round-trips preserve authored bytes on 17x3 padded rows; fresh snapshots
reflect a later GPU depth/stencil clear. Both RGBA/BGRA half layouts cover finite,
subnormal, signed-zero, infinity and NaN values. A real linear SampleLevel checks
interpolation of decoded texels, and pipeline reuse is verified. There were no
debug-layer errors. This does not establish guest-game alias compatibility.

Indexed primitives now lower into explicit 32-bit point/line/triangle lists.
The ps3recomp incremental strip/fan assembly resets at the actual guest restart
value, with no truncation of a 32-bit marker for a 16-bit input. Hardware strip
cut is disabled. Native disjoint point/line/triangle lists retain RPCS3's marker-
skipping contract; connected and quad primitives reset incomplete tails. Loops
close each complete segment, and quad strips use the donor's triangulation.
Non-indexed fans/polygons/quads/quad strips/loops use the same 32-bit assembly;
the previous 65535-element limit and shared line-loop overrun path are bypassed.
Big-endian index decoding, short/empty primitives and expanded-view byte-size
overflow are checked. Flat-shading/provoking-vertex parity with RSX is unverified.

Polygon fill offset now sets slope-scaled bias and the donor's rounded/saturated
integer depth bias. Raw guest float bits participate in the renderer PSO key;
fractional values are not lost from cache identity. Non-finite slope factors are
rejected, NaN units become zero, and disabled offset clears both fields. This
ports the donor conversion; exact RSX depth-bias scaling, fractional-unit
emulation and point/line offsets are not established by the component tests.

The primitive probe renders a 65540-vertex expanded draw on WARP, checks that
16-bit truncation loses that geometry, and renders a strip split by a custom
restart value. Authored CPU index sequences cover restart, winding, quad strips,
closed loops, 16-bit marker range, empty tails and overflow. The depth-bias probe
renders depth-only passes into D16/D24/D32 and checks positive/negative constant
and slope offsets, disabled offset and integer rounding/saturation/key identity.

Optional spatial presentation now uses the ps3recomp FXAA and area/Catmull-Rom
shaders directly. The native pass owns its descriptors/resources to the producer
fence; pipelines are cached per device. FXAA copies the canonical RGBA8 frame
before RGB-only filtering, preserving alpha. Area reduction uses intermediate
steps when an axis would exceed the donor's 11:1 tap limit; enlargement uses
the donor's bicubic kernel. Output dimensions can be configured independently
of guest dimensions; the default remains the existing bilinear RGBA8 path.

The optional C ABI in D3D12PostProcessAPI.h exposes
rpcs3_core_set_d3d12_postprocess(flags,width,height): flags 1=FXAA, 2=area/bicubic;
both dimensions zero keep guest dimensions. Invalid flags, unpaired dimensions
or dimensions beyond the D3D12 limit return E_INVALIDARG without altering the
current settings. Reads/writes are atomic under the presentation mutex. These
controls take effect at the next flip and do not transfer swapchain ownership.
The host must bind the exported function to expose these choices in its UI.

The spatial probe uses WARP with the debug layer: FXAA softens an authored
stair-step edge while preserving per-pixel alpha, flat regions remain unchanged,
checkerboard area reduction averages pixels, bicubic enlargement preserves a
constant color, and staged 16:1 reduction is verified. The actual C ABI setter
is compiled/tested for validation and concurrent reads/writes. No debug-layer
errors were reported. The full frontend/DLL export integration is not tested.

SMAA 1x now runs the reference high-preset edge, blend-weight and neighborhood
passes using the donor's embedded SMAA source and original Area/Search tables.
Table resources and compute-independent graphics pipelines are cached per device;
edge/weight images and descriptor tables are unique to each invocation and retained
to the producer fence. The edge image is cleared before discard-capable edge
detection. The neighborhood pass copies the input first and writes RGB only.
Flag 4 selects SMAA through the existing postprocess C ABI; selecting FXAA and
SMAA together is rejected without changing settings. Imported reference table
headers retain their upstream copyright/permission notices.

Optional final-frame sharpening adapts the donor's two-radius color kernel,
contrast attenuation, grain suppression and neighborhood clamp. The independent
C ABI rpcs3_core_set_d3d12_sharpening(strength) accepts finite 0..1; zero disables
it. The existing flag/dimension setter preserves this independent setting. The
pass follows spatial AA and preserves alpha by RGB-only writes over a copied
snapshot. This is a spatial SDR output filter, including the composed HUD;
it does not claim the donor's scene-only depth/near/far attenuation or FP16 HDR
squeeze. Those depend on scene/projection inputs not supplied by this flip path.

The spatial probe now executes all three real SMAA passes and checks stair-step
smoothing, alpha preservation, clear edge/weight results on flat input, and shared
pipeline/table reuse across calls. The sharpen probe compares GPU pixels to an
independent CPU formula for a soft texture, verifies neighborhood bounds and
zero-strength identity, and checks flat-input/alpha preservation. It tests the
actual setter's finite/range validation and setting preservation. WARP debug-layer
errors remain zero. Run only this group with Run-ReuseTests.ps1 -Targets spatial;
the default invocation still runs every group. Test failures now print their
exception instead of opening a Windows error-reporting dialog.

HDR presentation is now explicit host opt-in through
rpcs3_core_set_d3d12_hdr(output_space,source_transfer,white_nits). Output 1 is
FP16 scRGB (linear BT.709, 1.0 = 80 nits); output 2 is R10G10B10A2 HDR10
(PQ/BT.2020); output 0 restores the existing SDR RGBA8 path. The source transfer
is sRGB=0 or linear=1, and reference white must be finite, positive, <=10000 nits.
The host configures and checks its own swapchain/color-space support:
DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 for scRGB and
DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 for HDR10. The renderer does not
change a swapchain, infer display support or install a runtime.

The HDR10 pass uses the donor's BT.709->2020 matrix, PQ curve and half-10-bit-step
dither. sRGB sources are decoded before encoding. An explicitly linear HDR source
bypasses intermediate RGBA8 output, preserving negative scRGB values and values
above 1.0. SDR-only AA/scaling/sharpening filters cannot be enabled on that native
linear path; setters validate the combined settings atomically and reject such
combinations. On an sRGB source, optional SDR filters run before HDR encoding.
This supplies output encoding, not inferred scene HDR, inverse tone mapping,
per-title float-target promotion or a claim of extra detail in an SDR frame.

rpcs3_core_acquire_d3d12_frame_ex returns an owning texture reference and a
32-byte versioned frame descriptor (size, color-space ID, DXGI format, dimensions,
reference white and serial) from one publication snapshot. Configuration changes
cannot relabel an older frame. Hosts retain both texture and SRV to their own
fence, as with legacy acquisition. HDR is off by default; legacy acquisition
remains unchanged, and HDR-aware hosts must opt into the new contract.

The WARP HDR probe checks linear highlights above 1, negative values, sRGB decode,
200-nit reference white, scRGB output and PQ/BT.2020 values against CPU equations,
including dither/10-bit quantization tolerance. It checks atomically acquired
format/color/serial metadata, COM ownership after frame replacement, invalid
settings and SDR-filter conflicts. The spatial tests still pass. Debug-layer
errors are zero; no HDR monitor, installed frontend or Xbox output was tested.

The temporal donor requires scene selection, camera matrices reconstructed from
c0-c3, previous per-object transforms, depth, jitter and persistent histories;
TAA/FSR/DLSS share those inputs. The renderer now has camera/object-motion
foundations and an experimental live subset, but has not completed or verified
all of those contracts. The donor's DLSS/Streamline paths additionally load external
bridge/model DLLs and own desktop presentation integration. These are outstanding
applicability/integration work, not completed temporal features.

Remaining work: temporal feature contracts/applicability, final core link
and cumulative validation. Existing PSO,
shader disk cache and DRED integration must be reconciled rather than duplicated.


## Integrated translation-unit probe (2026-12-06)

Probe-RendererCompile.ps1 -ReferenceRoot <full-rpcs3-checkout> -Partition App
snapshots the CURRENT local RSX tree into a content-addressed overlay, compiles
all 17 active D3D12 translation units with actual RPCS3 headers and
WINAPI_FAMILY_APP, then creates renderer-validation.lib. D3D12Overlay.cpp remains
the deliberately excluded retired desktop overlay. The neighboring rpcs3-xbox
checkout supplies only missing surrounding headers; its RSX implementations are
not substituted for this tree. Desktop compilation also passed during diagnosis.

The compile exposed and corrected display-dimension endian conversions, a
missing alignment include, DRED logger syntax and inherited pipeline-library/
shader-cache compile errors. Cache reconciliation also corrected manifest append
flags, idle-writer notification, detached worker lifetime, serialization locking,
rejected-blob accounting, lazy blob lifetime and FXC read-ahead's fxc/ path.
The pipeline_library regression compiles the entire production cache body with
a native Win32 file adapter and runs it against the WARP pipeline library. It
passes native Load/Store/Serialize, four-record manifest append/reload, idle
writer flush, invalid driver-blob recovery, prebuild cancellation and repeated
joined shutdown/reinitialization. Filesystem adapters and renderer-owner callers
remain outside this probe; no full-core shutdown behavior is claimed.

This is stronger than extracted-method probes: the full renderer source units
compile without replacing their methods with stubs. The resulting static archive
is not a final core DLL link and does not resolve all emulator implementations.
No guest, AppContainer or Xbox behavior is proved. The reference checkout has
RSX/core differences; full-core compatibility remains unestablished. Results and
source hashes are under tests/build/renderer-probe/<hash>/App/result.json and
its source-manifest.json. This is a remaining final integration gate, not a
claim that all goal requirements or temporal features are finished.


## Temporal scene contracts (2026-12-06)

D3D12TemporalCamera.h ports the donor's perspective-camera reconstruction and
pivoted clip-matrix inverse. D3D12TemporalScene.h ports its conservative CPU scene
selection policy: last display-copy dependency, largest sampled offscreen target,
at least quarter display area, RGBA8/FP16, 16 depth-tested draws, last written
depth surface and last matching opaque camera. The records require resource
incarnation IDs; guest addresses alone do not establish identity. Headers retain
the donor MIT attribution. The camera routine additionally rejects non-finite
inputs, zero viewport depth scale and non-finite outputs, and commits output only
on success. No camera is invented for orthographic or unrecognized programs.

Run-ReuseTests.ps1 -Targets temporal_scene passes independently authored P*V
matrices for rotated/translated cameras, lens shifts, finite/infinite far planes
and viewport depth transforms. It checks world-position reconstruction and depth
against the original projected points, invalid inputs, scene/copy/depth choice,
HUD exclusion, missing-camera rejection and cleared failure output.

These are tested temporal prerequisites, not live TAA. Optional renderer
draw/resource recording is now connected as described below. Shader semantic
applicability, jitter, image-history buffers and temporal resolve remain
outstanding; the live object-motion subset is described below. No temporal API is exposed.
The next integration must retain exact GPU resources and draw constants through
their submission, handle frame discontinuities, and avoid treating the donor's
c0-c3 convention as a universal RSX shader rule.


### Live draw-record capture foundation

Set process environment RPCS3_D3D12_SCENE_CAPTURE=1 before renderer creation to
opt into CPU-only scene diagnostics (default off). Each submitted draw records
the actual bound colour/depth resources, depth/blend/write-mask state, fragment
surface dependencies before snapshot/alias conversion, and c0-c3 read by guest
register IDs rather than the shader's compact upload order. Camera constants are
16-byte aligned for the RSX SIMD upload helper. A candidate matrix is still not
proof that the shader uses those registers as a camera.

Scene resources are held by owning COM references until the CPU records are
consumed at the next flip, so an invalidated/replaced resource's pointer cannot
be reused as the same identity during selection. Command storage independently
retains GPU uses through fences; the diagnostic references do not replace it.
A frame is bounded to 16,384 draws, 128 resources and 512 MiB of allocation
footprints. Exceeding a bound marks the whole frame incomplete; it does not
silently use its prefix. MRT draws currently mark capture incomplete until their
scene-output contract is integrated. Skipped flips reset capture, and missing
or CPU-backed display surfaces cannot accidentally inherit a prior selection.
This diagnostic capture is not the completed generic temporal draw contract.

At flip the renderer logs status, incomplete flag, draw/resource counts and
selected scene/camera draw indices, then releases the CPU capture. No GPU pass,
jitter, game constants or image is changed. The WARP temporal_scene probe now
also verifies real resource pinning after the caller releases its reference,
per-draw records, complete selection, reset, and whole-frame rejection at draw
and resource limits. The 17 renderer translation units compile in App partition
with the hooks connected; no guest temporal behavior has been verified.


### Previous-object constant history foundation

D3D12MotionHistory.h adapts the donor's previous-mesh/range lookup, nearest
placement choice and duplicate-claim guard. Draws can change their range split:
the preceding old first-index boundary chooses a bank; first/count are excluded
from mesh identity. Identity is compared exactly after sorting rather than relying
on hash equality. Candidate placements still use the donor c8-c10.w convention,
which requires shader-specific applicability before GPU velocity can be trusted.

The optional scene-capture path now records full, immutable CPU snapshots of the
468 guest vertex float4s, viewport depth scale/offset and branch bits before shader
constant relocation. Equal banks are shared, with hash collisions checked against
all register bits and metadata. Current and previous scene snapshots are bounded
to 4,096 banks and 16,384 candidate draws each. A bound violation rejects the
history rather than passing a prefix. The previous scene survives copy-only
batches; skipped/incomplete frames and rejected scenes clear temporal continuity.
Matching results own their prior constants independently of a history reset.

The live identity includes current shader IDs, primitive/draw command, vertex
base values, target/depth guest addresses, index format/address/location, all
enabled vertex array formats/addresses/strides/frequencies and texture 0/1
address/format/dimensions/pitch. Inline/immediate and blended draws currently
remain outside this diagnostic candidate stream; the donor's alpha-blend velocity
shader contract is not ported. Matching equal state does not prove dynamic guest
vertex contents stayed unchanged.

Run-ReuseTests.ps1 -Targets motion_history passes split-range, duplicate-instance,
nearest-placement, distance guard, supplied camera step, immutable bank/dedup,
copy-only retention, discontinuity, capacity and invalid-input cases. The actual
renderer records feed this history. Flip logs now use the camera-step estimator and cut/rate guards described below.
Motion shader twins and GPU velocity buffers are now connected experimentally
as described below; jitter/image-history resolve remain outstanding;
these diagnostics do not alter the game image or establish temporal AA quality.


### Camera step, cuts and clip reprojection

D3D12MotionCamera.h adapts the donor cut/reach functions and the previous-clip
transform. The CPU history estimates placement translation using the upper median
on each axis from up to 1,024 accepted opaque correspondences. The last valid
single-frame estimate predicts the next match search. Pairing reach follows scene
time with the donor 60 Hz slack and 5..10-unit clamp. The cut policy uses a
25-degree/2-unit baseline, widens at slower rates only for a continuing move,
and resets prediction on cuts, absent measurements or copy-only gaps. The first
recorded draw supplies the monotonic timestamp; no timer is guessed from Present.

The selected scene now retains the actual viewport-depth constants alongside its
camera result. A validated matrix feeds the camera tracker without reconstructing
it with a fabricated viewport. The previous-clip transform is previous camera times
translation times inverse current camera, with finite output checks. Timestamp
reversal, non-finite measurements and invalid cameras invalidate continuity. A
copy-only gap cannot promote several frames' displacement to a next-frame step.

The renderer's optional capture now feeds the estimator, pairing reach and camera
tracker and logs measured/cut/widened/reprojection flags. It still performs no GPU
velocity or temporal image pass. The camera-relative c8-c10.w convention remains
a program-specific applicability requirement, and forward-vector cut detection
is the donor policy rather than proof that every camera discontinuity is caught.

Run-ReuseTests.ps1 -Targets motion_history,motion_camera,temporal_scene passes
the imported donor cut/reach regression cases, projected-world-point validation
of the clip reprojection, median/ownership tests, gap/prediction handling,
cut/reseed, clock reversal and invalid inputs. These are CPU/component tests;
no guest, actual camera capture or temporal image quality has been verified.


### Dual-position shader variants and native velocity probe

D3D12MotionShader.h adapts the donor's dual vertex execution and colour-plus-
velocity policy to the CURRENT renderer's generated HLSL, root bindings and
constant relocation. It creates guarded variants of the canonical generated
sources, runs the vertex body with current and previous banks, preserves prior
branch bits and scale/offset matrix, and passes both clip positions to the
fragment stage. Fragment execution retains original colour/depth/discard logic
and adds current-minus-previous UV velocity (Y down) to target 1. Non-finite
velocity or invalid clip W gives zero velocity. The alpha-blended variant uses
the donor half-alpha coverage rule, and its live standard-alpha blend/PSO contract is now wired as described below.

Both banks use the existing b1 root CBV: each is 8 KiB, retains the 468-register
and branch-bit offsets, and uses reserved tail space for the previous viewport
matrix. pack_motion_constants uses the original shader relocation IDs for BOTH
banks, or the full bank for indexed constants. The CPU object history now also
retains and deduplicates the exact prior scale/offset matrix.

When optional scene capture is enabled, the renderer lazily builds/compiles
variants from actual current shader sources through its normal shader cache and
compiler pool. They retain the original constant/texture metadata and remain
separate from the ordinary shaders and PSOs. The diagnostic variant cache is
bounded to 256 attempted shaders and 64 MiB of retained source/DXBC (not FXC's
transient allocations). Unsupported or failed variants do not replace a draw.
Vertex-texture history, multi-colour guest fragment outputs and altered source
shapes still require separate integration and are rejected by this builder.
With the separate object-motion opt-in described below, the renderer now binds
supported motion PSOs and records velocity with the original draw. It does not
replay guest colour/depth or apply jitter/temporal resolve.

Run-ReuseTests.ps1 -Targets motion_shader passes real FXC compilation/reflection
of both variants and a WARP draw/readback with independently authored synthetic
vertex/fragment bodies. The draw exercises prior branch bits, dynamic constant
selection, loop/conditional execution, compact register IDs, previous viewport
translation, exact colour/alpha preservation and UV velocity against CPU values.
Reflection confirms previous bank/branch/matrix offsets. It also checks full-bank
packing, bad IDs, unsupported/idempotent source rejection and identifier-aware
rewrites. This does not execute an actual decompiled guest program or prove
shader applicability for any game; the optional live variant path needs that
runtime evidence as well as the remaining temporal GPU integration.


### GPU velocity targets and camera fill

D3D12MotionTargets.h adapts the donor RG16F target, 4096 unset marker and
far-camera reprojection into native D3D12 resources. Each scene/frame gets fresh
raw/output textures and descriptor heaps. Creation records no commands; the
caller pins the complete owner before begin clears the raw target or resolve
records any GPU use. Explicit begin/write/seal rules prevent accidental reuse
of a resolved frame. The source scene resource is owned to preserve identity.
The two new allocation footprints are capped at 256 MiB before allocation.

resolve_motion_targets preserves object-written vectors and fills only unset
pixels with the previous-clip camera transform. Missing/invalid camera data,
non-positive previous W, non-finite/half-overflow vectors and camera cuts remain
unset; a cut invalidates object vectors too. These are invalid-history markers,
not fabricated stationary motion. Pipeline/root owners travel with each frame
so cache/device replacement cannot free in-flight objects.

The optional live scene-capture path now allocates/clears/resolves these targets
for a selected, single-sample scene and retains them in producer command storage
through its fence. It resets/restores sample positions around the fullscreen
pass. A resource lookup returns an owning reference from captured incarnation
IDs. Failure is latched/logged for that renderer; unsupported MSAA attachments
remain pending integration. Source colour/depth are not modified by these passes.

The scene-capture flag alone still generates camera-only diagnostic motion.
The separate experimental OBJECT_MOTION flag now binds supported object twins
and validates their per-pixel claims, as described below. Camera-only diagnostics
are not treated as complete object velocity. Neither mode currently feeds
TAA/FSR/DLSS. Remaining unsupported draw contracts are listed in the live-object
section rather than silently treated as camera-only motion.

Run-ReuseTests.ps1 -Targets motion_targets,temporal_scene passes WARP readback on
17x3 padded surfaces. The authored GPU test writes a known object rectangle and
checks that it survives while unset pixels match independent per-pixel CPU camera
reprojection. It separately checks no-camera, cut, NaN and behind-plane rejection,
fresh frame ownership, pinned source, lifecycle guards and captured resource
lookup. The D3D12 debug layer is enabled and reports zero errors. This does not
prove live object velocity or guest temporal image quality.


### Viewport-correct camera reprojection

The camera tracker now composes the actual CURRENT renderer scale/offset matrix
on both sides of the guest camera reprojection. Its image-space transform is
A_previous * P_previous * T(step) * inverse(A_current * P_current), where A is
exactly the CPU matrix passed to HLSL mul(clip,scaleOffsetMat). This matters for
Y inversion, viewport subrects and changing depth scale/offset. Forward-vector
cut detection continues to use guest camera orientation, not the viewport.

camera_constants now owns the full viewport matrix. The live CPU capture fills
it from the same scale/offset bytes stored with the object's immutable bank;
scene selection preserves that complete record. Non-finite or singular viewport
transforms invalidate camera continuity rather than producing a usable matrix.
The initial identity default is only for explicit CPU callers/fixtures; live
renderer capture always supplies the real matrix.

motion_camera tests independently project world points through different guest
cameras and both viewports, then compare reprojection at several depths. They
cover XY/Z scale/offset, Y flip and translation/rotation. motion_targets also
feeds the actual tracker matrix to a WARP velocity pass and compares per-pixel
readback against independent analytic viewport equations, with zero debug-layer
errors. Temporal scene/history and native target regressions pass. This fixes
camera-field coordinates; live object-vector binding and temporal resolve remain
outstanding.


## Live object motion draw integration (experimental)

RPCS3_D3D12_OBJECT_MOTION=1 (set before renderer creation) enables scene capture
and the first live object-velocity path. It is off by default. For supported
single-target, single-sample, opaque full-RGB draws, the renderer binds a twin
PSO and both constant banks BEFORE the existing single Draw call. There is no
second execution of guest colour blending, depth writes or stencil operations.
D3D12Traits::describe_pipeline is shared with ordinary PSO construction, and
motion_pipeline_desc preserves its root, colour slot 0, raster/depth/stencil,
sample mask and topology while adding the motion attachment. Shader-cache
recovery and disk PSO persistence also apply to the variants.

The live lookup uses the same nearest/range algorithm as the final frame match.
A provisional lookup does not settle claims from draws that have not arrived.
Each pixel therefore carries the candidate ID in a temporary RGBA32F attachment;
the final RG16F field reads an immutable CPU-resolved validity table. A later,
closer claimant can invalidate the earlier claimant's pixels without replaying
guest colour or depth. Unmatched objects still stamp their IDs and are rejected
per pixel. Invalid object clip positions retain the unset marker; camera fill
is applied only to unwritten background, not to rejected object pixels. Claim
IDs are checked before reading the GPU table, and invalid/out-of-range IDs reject
history rather than reading beyond that upload.

Per-frame target sets are pinned BEFORE clears/draws, retain their scene
incarnation, survive command-capacity drains and are submitted with normal frame
storage ownership. They are bounded to 8 target sets and 256 MiB of combined raw/
output texture allocation footprints (claim uploads are additional small owned
buffers). The motion-PSO cache pins both original and variant PSOs, bounded to
256 entries. Expanded 16 KiB constant views occupy the current draw's fresh CBV
slot, so earlier draws' descriptors are not rewritten. Native frame history stays
separate from the ordinary cached guest shaders/PSOs.

Unsupported colour-writing draws or later colour clears mark that target's
motion incomplete. Such a target is not published as usable object motion.
MSAA, guest MRT, other blend modes/logic-op output, partial RGB writes, inline/immediate
vertices and vertex-texture history still require integration. Program-specific
camera/placement conventions and dynamic guest vertex contents also remain
applicability concerns. This is an intermediate implementation, not completion
of the full port. The simpler scene-capture flag alone retains camera-only
GPU diagnostics. Neither mode currently alters the presented frame or feeds
TAA/FSR/DLSS; jitter, temporal image histories and resolve remain outstanding.

Component evidence: motion_shader executes the actual descriptor policy on WARP,
preserves colour/alpha, reads back expected velocity and exact draw ID, and
checks depth under LESS with one colour-plus-motion pass. It verifies copied
raster/depth/stencil descriptors and rejects unsupported blend/MRT/MSAA policies.
motion_targets checks accepted/rejected tagged rectangles and out-of-range IDs
with GPU readback and zero debug-layer errors. motion_history checks provisional
lookup and final duplicate rejection. Actual RPCS3 guest execution, game image
quality, AppContainer and Xbox behaviour remain unverified.


### Standard-alpha object velocity

The live object-motion path now also accepts the donor standard source-alpha,
one-minus-source-alpha, ADD RGB blend. Slot 0 retains ALL original guest blend
state, including its separate alpha equation. Slot 1 uses a distinct alpha-coverage
fragment twin and binary selection at source alpha >= 0.5: both the velocity and
its draw ID are taken whole or preserved whole. Fractional draw IDs are never
created by blending. Alpha variants use a separate shader-cache key and the
ordinary PSO's identity still distinguishes its blend/raster/depth state.
The fragment builder locates the actual SV_TARGET0 output, rather than assuming
its guest output register is always ocol0.

Blended candidates have a distinct mesh-identity domain, retain prior constants,
and participate in final GPU claim validation. They do not contribute to the
camera-step median or to the minimum 16 opaque draws that establish a scene.
Frames containing only blended candidates retain the prior complete scene and
mark a camera gap instead of replacing its baseline. Other RGB blend equations
(additive, multiply, etc.) remain unsupported for object velocity and invalidate
the affected target's temporal completeness; they continue rendering ordinarily.

motion_shader's native WARP regression now reads colour, alpha, velocity, exact
integer-valued draw IDs and depth for alpha .4, .5 and .8. It verifies the actual
slot-0 equation and the binary motion/ID selection around the threshold under
LESS depth testing, and compiles a renamed target-0 output. The debug layer reports
zero errors. motion_history separately checks exclusion of numerous blended
matches from the camera median and refusal to establish a scene from alpha
cards alone. These component results do not establish guest image quality or
complete the remaining temporal feature contracts.


## Native TAA history and three-pass resolve foundation

D3D12TemporalAA.h adapts the donor rsxc_taa.inc shader into native immutable
D3D12 frame owners: motion/depth-tag preparation, YCoCg Catmull-Rom history
resolve with neighbourhood variance clipping/disocclusion rejection, and RCAS
output. The original shader is attributed in postprocess/rsx_taa.h. The new strict
velocity flag preserves rejected object-motion markers instead of replacing them
with camera motion, and non-finite/out-of-range depth rejects history.

Each recorded frame owns source/depth/velocity/history references, fresh motion,
history and output textures, descriptor heaps and pipeline/root references.
Creation records no commands; callers retain the owner before recording. Output
begins with a copy of source RGBA, and the output shader writes RGB only, so alpha
is preserved exactly. No ping-pong surface is overwritten while a prior GPU frame
may still read it. New texture allocation footprints are bounded to 256 MiB.
History publication retains just the preceding history texture, not an unbounded
chain of frame owners, and must happen after actual producer queue submission.

The history contract checks device, scene identity, epoch, consecutive sequence,
dimensions, source format and camera validity. Gaps/cuts/config changes cannot
silently follow an unrelated image. Inputs must be immutable single-sample 2D
textures in pixel-shader-resource state: RGBA8 or signed-HDR RGBA16F colour,
R32_FLOAT depth and RG16F velocity. The depth convention currently requires a
positive view-depth numerator; reverse-depth support remains pending. The original donor FP16 squeeze was positive-only; the signed HDR adaptation
described below now preserves negative RGB. Reverse-depth support remains an
explicit integration requirement.

Run-ReuseTests.ps1 -Targets temporal_aa executes eight 17x3 WARP frames with real
padded readback. It checks history blending against independent grayscale CPU
weights, depth disocclusion, rejected object motion, cuts, invalid depth, RCAS
against a CPU scalar case, positive FP16 HDR and exact RGBA8/FP16 alpha retention.
It also checks history continuity/format/size/epoch guards and repeated-recording
rejection. The debug layer reports zero errors. The header is compiled with the
renderer translation units, but the passes are NOT yet invoked by guest draws.

The remaining live gate is the donor's split timing: after scene/post processing,
before HUD. This streaming renderer learns its last display-copy dependency at
flip, after those draws executed; filtering the displayed frame then would also
filter HUD. A valid draw-order/split contract, matching depth snapshot, scene-only
jitter and history publication must be connected before exposing live TAA.
This component work does not substitute a post-HUD filter for the requested
full temporal integration; FSR/DLSS and the original goal remain unfinished.


## Temporal jitter planning and native vertex execution

D3D12TemporalJitter.h adapts the donor Halton(2,3) phase sequence (default 8,
configurable 2..64), valid-scene-only advancement and repeated-flip hold policy.
It produces pixel offsets and the corresponding D3D clip displacement. Its CPU
plan checks the selected scene/depth target, c0-c3 reads, validated perspective
shape within the donor tolerance and the full viewport. Physical constant banks
shared with ineligible consumers are excluded; deduplicated CPU banks are not
misidentified as physical GPU bank addresses. Plans are bounded to 16,384 draws.
The native plan requires known viewport metadata rather than assuming an absent
viewport describes the whole scene.

The motion vertex twin now accepts an explicit clip-jitter pair in unused current
bank tail space. Current/previous temporal positions remain unjittered, and only
the raster SV_Position receives jitter times clip W. A zero-offset branch leaves
non-finite W untouched instead of creating 0*infinity NaNs. pack_motion_constants
validates explicit jitter, preserves both immutable guest banks and defaults to
zero, so existing live object-motion draws are still NOT jittered.

temporal_jitter checks independently authored first-eight Halton points, phase
wrap/hold/gap/reset/configuration, pixel-to-clip conversion, scene/depth/camera/
program/viewport eligibility, shared-bank exclusion and capacity/invalid-input
handling. motion_shader additionally captures real WARP VS outputs through
stream output: three raster positions move by the requested offset while both
temporal positions stay unchanged. It also checks the zero-offset/infinite-W
case and reports zero debug-layer errors. Existing colour/alpha/ID/depth tests
still pass with zero jitter.

This is the tested jitter contract, not live TAA activation. The renderer still
needs a complete pre-HUD split/submission contract and matching depth snapshots.
The donor plans jitter over a complete recorded batch; this renderer may submit
mid-frame for capacity, guest synchronization or readback. Jitter must not patch
an already submitted bank or affect only a suffix of a scene. The remaining live
integration must track those submission boundaries and place temporal work before
the display-copy/HUD draws, preserving guest synchronization semantics. Applying
jitter speculatively to every perspective draw is not implemented as a shortcut.


## Command-list boundaries and temporal insertion foundation

D3D12CommandSegments.h now owns ordered closed prefixes and their allocators.
A split allocates a fresh allocator/list before closing the existing recording,
then retains that prefix rather than resetting away unsubmitted commands. The
storage wrapper initializes the continuation's descriptor heaps; a live caller
must restore its other graphics state before recording continuation draws.
Up to 64 boundaries are retained per storage/fence interval. Capacity/duplicate
boundary refusal leaves the current list recording. Pending work cannot be
silently cleared by reset; retired owners survive until a completed fence.
The owner is noncopyable, and aliased insertion/tail/prefix lists are rejected.

Submission can place one closed temporal list AFTER a named prefix and BEFORE
its following guest-copy/HUD commands. The complete prefix/insertion/tail batch
uses one ExecuteCommandLists call, preserving its resource-decay boundary as
well as command order. Missing boundaries reject insertion before submission.
No scene/HUD split heuristic has been enabled yet; this is the tested command
mechanism needed to implement the donor's before-HUD timing.

Renderer label release, semaphore acquire, capacity drain, debug submission and
flip now route through resource_storage::execute. Both frame slots report actual
submission epochs to the render-thread owner, without resetting that epoch at a
capacity drain. Readback accepts an optional submission callback; the renderer
uses it to submit pending prefixes and its closed readback tail in ONE call,
then waits for its existing fence. Thus readback does not skip prior geometry or
introduce a separate implicit resource-decay boundary. Standalone readback keeps
its existing direct-queue default. The scaling-pass initialization upload is a
separate pre-frame submission and does not participate in scene epochs.

command_segments runs real WARP commands verifying prefix/insertion/tail values,
missing/duplicate/aliased boundary rejection, retained owners, 64-boundary refusal,
early-prefix ordering and the actual readback callback. It records explicit
buffer COMMON handling when testing separate Execute calls. The debug layer
reports zero errors. The batch harness compiles the actual production storage/
drain methods and checks split-prefix submission, completed retirement/reset,
GPU copy results and submission epochs for every capacity trigger.

Live temporal work remains pending after the boundary capture below: preparing
matching immutable depth,
patching only unsubmitted eligible jitter banks, inserting TAA there and
publishing history only after queue submission. The new command mechanism does
not by itself prove that scene/HUD timing is correct for any guest game.


## Streaming display-copy boundary capture

RPCS3_D3D12_TAA_CAPTURE=1 enables the experimental object-motion prerequisites
and records candidate display-copy boundaries. It does NOT enable TAA or jitter.
The hook runs after texture/vertex preparation and before the copy draw's root,
constant and draw bindings. A prospective scene selection temporarily appends
that copy record, validates its existing scene/depth/camera dependency, then
removes it; the actual copy later occupies the same draw-record index.

A successful boundary closes the prefix and continues on a fresh command list.
The hook restores the uploaded index-buffer view, constant blend factor and
sample positions; the ordinary draw path then binds root tables, pipeline,
render/depth targets, stencil ref, viewport and topology. Boundary metadata owns
the display/scene/depth resource incarnations and records their tracked states,
motion-candidate count and submission epoch. At flip, selection requires the
same final copy index, resources, an unsubmitted prefix and an unchanged epoch.
Already submitted geometry cannot be jitter-patched as only a suffix of a scene.

Skipped flips may leave ordinary GPU work unsubmitted. Such a prefix explicitly
taints temporal capture until a real flip submits it; a reset CPU draw index
cannot accidentally select that older prefix. The diagnostic hook now inserts
the immutable depth snapshot described below. Prefix-local motion preparation,
unsubmitted-bank jitter patching, temporal colour resolve/copyback and post-submit
history publication remain outstanding live integration.

Motion target allocations are now registered in the command-storage reference
budget on each use, including reuse after capacity drains. This accounts for
both raw and output textures across skipped flips, so those owners cannot grow
unnoticed merely because their per-frame map was cleared. The normal completed
capacity-drain path retires the GPU uses before reclaiming storage.

Evidence: temporal_scene tests prospective selection without retained temporary
records. command_segments tests the selected final boundary/resource/epoch guards,
submitted-prefix rejection and skipped-prefix taint. temporal_split_draw executes
an indexed WARP draw with constant RGB blend across a fresh list and verifies
original RGBA output with zero debug-layer errors. The production storage/drain
harness additionally exercises the GPU-reference budget with a synthetic byte
counter, without claiming a 512 MiB physical allocation. These are component
checks and renderer compilation evidence, not a guest scene/HUD timing proof.


## Immutable depth snapshots at the selected copy boundary

D3D12TemporalDepth.h now provides command-free snapshot creation and explicit
recording. It copies the source depth/stencil resource into a compatible typeless
resource with shader reads allowed, then samples its depth plane into R32_FLOAT.
This handles typed originals and DENY_SHADER_RESOURCE without creating an invalid
SRV on the original or copying UNORM depth bytes as R32 float bits. Source state
is restored, and original depth/stencil data are never written by the pass.
The copy retains depth/stencil resource flags where required but removes DENY;
new copy/output allocation footprints are bounded to 256 MiB per snapshot.

The TAA_CAPTURE diagnostic now creates a separate closed command list for this
snapshot and submits it at the selected recorded boundary, before the guest copy
and later depth/HUD work. The insertion owns its allocator/list through the same
producer fence, and command storage retains the full depth-pass owner and counts
its texture footprints. Failed/unsupported snapshots leave the ordinary frame
submission in place and latch a diagnostic failure. No jitter or temporal colour
resolve is enabled by this diagnostic mode yet.

temporal_depth verifies 26 immutable 17x3 snapshots: typed and typeless D16, D24,
D32 and D32S8; typed originals denying SRV access; restored DEPTH_WRITE and
GENERIC_READ states; unchanged repeated snapshots; later clears; replacement of
the pipeline cache; and padded R32 readback. An actual prefix/insertion/tail test
clears depth to .25 before the boundary and .75 afterwards, proving the inserted
snapshot sees .25 while the continuation sees .75. The debug layer reports zero
errors. temporal_aa now also consumes these snapshots from denied-SRV D32 inputs
for its history/depth-rejection/HDR/alpha tests, retaining the NaN raw-depth case
separately.

Remaining integration includes patching only eligible unsubmitted jitter banks,
temporal colour resolve/copyback
at the same boundary, and post-submit history publication. Captured resource
states and draw-order heuristics still require guest runtime validation; native
component tests and translation-unit compilation do not establish game quality.


## Prefix-local motion capture at the selected copy

Motion correspondence, duplicate claim resolution, opaque scene threshold and
camera median now accept an explicit recorded-draw prefix. TAA_CAPTURE freezes
that prefix at the selected copy; draws after it cannot steal an earlier claim
or enter the next scene history. The ordinary non-split diagnostic keeps its
whole-frame behavior. Invalid prefix lengths are rejected; an empty prefix is
valid and cannot establish a scene. Overflow still invalidates the entire batch.

The boundary pins the raw motion resource that actually existed at that point.
A field first created later is ineligible even if it uses the same scene colour
resource. A fresh motion snapshot owns its source raw resource and destination
textures; recording copies raw RGBA32F (including draw IDs) and restores the
source to RENDER_TARGET for the continuation. Resolution of the snapshot uses
only prefix claims and the prefix camera, producing immutable RG16F output on
the same insertion list as the depth snapshot. The original field can still be
written and resolved later. Both allocation footprints and full pass owners are
retained in command storage before recording their first GPU use.

Evidence: motion_history tests a closer post-copy duplicate that wins only the
whole-frame claim, the prefix camera estimate, empty/out-of-range bounds,
exclusion of suffix objects from next history, and a suffix unable to complete
a 15-draw scene. motion_targets executes actual prefix/insertion/continuation
lists in one queue submission: the snapshot preserves (.125,-.25) while a later
source overwrite resolves to (.5,.75), with zero debug-layer errors. Existing
camera, command segment, depth snapshot and TAA component tests also pass.
This remains diagnostic capture; no guest colour resolve or jitter is enabled.


## Opt-in temporal colour resolution at the scene copy

RPCS3_D3D12_TAA=1 now enables the existing split capture and object-motion path,
then runs temporal colour resolution on the insertion list before the selected
guest copy. RPCS3_D3D12_TAA_CAPTURE=1 alone remains diagnostic and does not change
scene colour. Both are off by default. Eligible complete scene prefixes now use raster jitter
as described below; incomplete jitter coverage retains unjittered accumulation.

The command-free taa_scene_pass factory allocates an immutable colour input and
three temporal textures with a combined 256 MiB budget. It validates device
ownership and retains the original scene resource. Recording snapshots the
pre-copy colour, runs motion/depth tagging, temporal resolve and RCAS, then copies
the result back to the scene and restores its captured resource state. The full
input RGBA copy plus RGB-only output pass preserves original alpha. Later guest
writes cannot alter this pass's input, history or output texture. Storage pins
the complete owner and accounts for all new textures before first recording.

History is published only after the actual queue submission including the
insertion. It requires consecutive capture sequence, same pinned scene resource
incarnation/device/size/format and valid camera reprojection. A missing or failed
eligible pass forgets history, including skipped/submitted/tainted prefixes. The
last committed scene resource remains owned to prevent pointer identity reuse.
Snapshots and temporal pipeline owners live through the producing fence.

Evidence: temporal_aa now exercises scene snapshot/copyback on all eight native
frames, including history blend, depth rejection, invalid velocity, cuts, RCAS,
positive HDR and exact alpha. It separately reads back guest output and retained
input; output matches the resolved texture byte-for-byte and input matches the
original uploaded RGBA8. The history-blending frame executes on an actual
prefix/insertion/continuation submission, including restoration of GENERIC_READ.
Component tests do not establish guest scene selection or game image quality.
Remaining live work includes wider jitter coverage and game validation;
full core linking is still unavailable in this RSX-only checkout.


## Transactional raster jitter and jitter-aware reprojection

TAA now records physical upload-bank incarnations alongside each draw's target,
depth, program constants and actual viewport. A selected copy freezes these
records. The planner requires complete coverage: every relevant scene colour or
matching depth-only draw must be eligible, not merely some of the opaque draws.
Unknown viewport/camera/program, shared scene/non-scene banks, absent twin banks,
MRT, overflow, prior submission or tainted prefixes prevent jitter. Compatible single-sample depth-only prepasses now use the dedicated raster-only
VS described below. Unsupported prepasses still prevent jitter; TAA can still
accumulate with zero current jitter when coverage is incomplete.

For complete prefixes, the existing eight-sample Halton sequence supplies clip
jitter to fresh per-draw twin CBVs. D3D12TemporalJitterUpload.h validates the whole
batch's device, upload heap, alignment, allocation size, non-overlapping banks,
finite offsets and unchanged submission epoch before mapping or writing. All
maps must succeed before any patch. The transaction retains the actual upload
resources rather than a mutable stream's latest generation. It changes only the
two raster-jitter floats after command recording; both guest constant banks and
both temporal clip outputs remain unchanged. Mappings stay owned until queue
submission. Abandonment restores the original bytes without another fallible
Map; successful submission finalizes the writes. No submitted bank is patched.

Temporal AA receives current and last committed clip samples. Camera depth
reprojection removes current clip jitter before its transform and adds previous
jitter to history UV. Object motion remains unjittered and receives exactly the
previous-minus-current jitter UV offset. Far-camera motion removes current
jitter before evaluating its unjittered background vector. Missing/failed passes
reset sequence/history; successful submission commits the sample with history.
A transition from jittered to unjittered accumulation retains the prior sample
for that frame's compensation.

Evidence: motion_shader now patches an already-recorded native stream-output
workload, rejects stale epochs/duplicate banks, verifies abandoned writes restore
the complete upload bytes, and proves raster-only displacement on the GPU.
motion_targets analytically checks background reprojection with nonzero current
jitter. temporal_aa checks nonzero previous/current jitter produces the expected
(-.1,-.2) UV history offset without changing depth rejection or original alpha.
Planner tests reject missing depth/colour banks while allowing unrelated targets.
Six component groups pass; native shader/target/AA probes report zero debug-layer
errors. All 17 renderer units compile for App (source SHA256
 d4e8fa13ab4dd469c48306e822ad538177bfd99945c363e867cfc10bb148e0d6).
These checks do not establish guest camera semantics, complete depth-prepass
coverage, final core linkage or game image quality.


## Raster-only jitter for depth and stencil prepasses

The live TAA draw path now prepares a fresh upload twin bank for single-sample
prepasses with no colour attachment or a fully masked single colour attachment.
It replaces only the vertex shader and CBV on the original draw, without replay
or an additional render target. The ordinary fragment shader, alpha/discard,
depth/stencil tests and operations, raster state and target layout are preserved.
The capped 128-entry cache pins each original PSO and its native variant; shader
compilation uses the same bounded variant cache and rejected-DXBC recovery path.
These draws now participate in the same complete-prefix planner and submission-
guarded bank transaction as colour draws. Unsupported prepasses still leave a
missing bank and prevent whole-scene jitter.

A motion VS cannot simply be paired with the ordinary PS: its added output
varyings can reorder hardware signature registers. The native linkage probe
caught that incompatibility. jitter_vertex_source instead leaves PixelInput
unchanged, evaluates the original VS once, and applies only the two tail jitter
floats to raster SV_Position. It shares the established byte offsets and guarded
zero-jitter behavior, while leaving branch bits and original guest constants
unchanged. No previous-pose evaluation is needed for a depth-only draw.

Evidence: four native WARP cases cover absent/masked colour attachments crossed
with passing/discarding ordinary PS. A separately sampled depth snapshot checks
D24 writes versus unchanged clear depth. A later EQUAL-1 stencil probe proves a
passing draw increments stencil exactly once, while discard leaves stencil zero.
Masked colour remains byte-equivalent to its clear. The complete PSO descriptor
is preserved except VS, and the actual command list receives the late jitter
bank patch. Five temporal component groups pass with zero debug-layer errors in
the native shader probe. All 17 renderer units compile for App, source SHA256
 a7f7c879e9c3501c041e61fd96c8ce11e893cb6c65d4a48897fdbb004762c535.
Guest camera semantics and image quality, final core linkage, multisample/MRT
and immediate/inline or vertex-texture program coverage remain unverified or
unsupported as previously documented.


## Signed HDR preservation in temporal history and sharpening

The donor TAA clamps negative RGB on input, inverse compression and output.
That disagrees with RPCS3's existing linear scRGB publication contract. HDR TAA
now preserves sign and hue using a common per-pixel scale based on
log2(1 + max(abs(RGB))) / 16. The inverse uses exp2(peak * 16) - 1, not the old
rational inverse's 1e-3 denominator guard that capped recovered highlights near
1000. Finite source RGB remains bounded to +/-65000 before FP16 history storage;
NaN sanitization remains conservative. FP16 logarithmic quantization introduces
rounding, so this is not bit-exact RGB preservation. Alpha stays bit-exact through
the existing RGBA copy plus RGB-only output write mask.

Temporal luminance weights use absolute signed luminance in HDR, avoiding
negative brightness bias. RCAS operates on the compressed signed interval
remapped to [0,1], then maps back before inverse log compression; the final
positive-only clamp is retained only for SDR. SDR shader behavior and its
independent scalar blend/RCAS fixtures remain unchanged.

Evidence: temporal_aa now executes twelve immutable native frames. Added pairs
cover (-2,.5,4) and (-16384,32768,65504), both without history and following their
matching preceding history; the latter source is clamped to 65000 as specified.
The history-following signed fixtures also enable RCAS. GPU readbacks check
moderate RGB within .025, large RGB within 1.5%, exact FP16 alpha and exact guest
copyback. Retained colour snapshots remain independent of rewritten guest
surfaces. Existing HDR output, SDR TAA and motion/depth/stencil shader probes pass.
This verifies component color behavior, not HDR monitor or guest-game output.


## FidelityFX provider/context contract (no bundled runtime)

The three donor workspaces and this checkout contain no matching FidelityFX DLLs
in the local file inventory, including ignored files. The rich donor contains AMD
API declarations only; its actual FSR 3.1 implementation is supplied at runtime
by external DLLs. Those files were neither installed nor downloaded. FSR GPU
algorithm validation therefore remains unavailable in the current environment.

D3D12FidelityFX.h now adapts the donor's bounded version query and retained DX12
context descriptor chain to an owned callback runtime. The caller must supply
all four API entry points plus a shared module/host owner; there is no arbitrary
DLL loading or desktop presentation ownership in the core. A shared context pins
that owner and the native device, retains its create/API/backend/version chain,
cleans up a partially returned context on create failure, and exposes immutable
configuration. Frames recording SDK work must retain this context to their fence.
Dimension or flag changes require a fresh context, preserving older GPU owners.

Version selection admits only FSR 3.1 and compares numeric versions: 3.1.10 wins
against 3.1.9, without accidentally opting into a 4.x-only device/provider path.
Two-pass provider enumeration is bounded to 64 entries and rejects changed
capacity, empty/failed lists, malformed versions and unavailable runtime owners.
Context creation records render/output dimensions, HDR/infinite-depth flags and
auto-exposure as in the donor. API failure codes propagate to the eventual caller
rather than reporting a successful filter. GPU resource preparation, validated
FSR dispatch, scene insertion, runtime provision and FSR/TAA history switching
remain outstanding integration work; this header is not live FSR activation.

The four copied AMD headers retain their MIT notices and source layout under
D3D12/ffx. One documented adaptation permits overriding FFX_API_ENTRY, avoiding
unresolved SDK function exports for a callback-only consumer. No AMD import
library or GDK dependency was introduced.

Evidence: the fidelityfx component target uses an actual WARP device with an
explicit callback test double for provider/context behavior. It verifies numeric
selection, bounds/failure paths, stable descriptor pointers, flags/dimensions,
partial/null create failures, dispatch error propagation and module ownership
through the final shared context. It does NOT execute or simulate FSR's GPU
algorithm and is not performance, image quality or DLL compatibility evidence.


## Native GPU input preparation for FidelityFX

D3D12FidelityFXInputs.h now adapts the donor's scene copy, linear-light pass and
FSR-specific motion pass into a command-free factory plus explicit recording.
Each frame pins its scene incarnation, depth/velocity, immutable colour copy,
fresh RGBA16F linear/motion textures, heaps, root and PSOs. New input allocations
are bounded together to 256 MiB. Device/shape/format/depth and jitter contracts
are checked before recording; all owners must be pinned before first GPU use.
The original scene state is restored after its copy. Linear colour, motion and
depth leave in NON_PIXEL_SHADER_RESOURCE, ready for the SDK compute dispatch;
velocity and immutable colour copy remain pixel-readable. No SDK algorithm or
output/copyback is dispatched by this preparatory component.

RGBA8 inputs use the exact piecewise sRGB transfer; FP16 inputs follow the donor
FSR contract of nonnegative finite HDR bounded to 65000. This differs explicitly
from the signed HDR TAA contract: native FSR signed-scRGB acceptance remains
unverified and must not be advertised from these preparatory tests. SDK colour
alpha is one, while the retained scene copy preserves original RGBA for a later
RGB-only output/copyback pass.

The shared temporal constants now have one constructor for TAA/FSR input passes.
FSR flag 4 bypasses the 3x3 depth dilation and uses zero, rather than TAA's unset
marker, for reset/invalid depth or unmatched object motion. Its UV vectors are
previous-minus-current without raster jitter; the SDK receives jitter separately.
Camera depth reprojection still removes current clip jitter before estimating
previous depth. Object vectors are calculated directly from the raw velocity,
avoiding cancellation through added/subtracted pixel UV coordinates. TAA retains
its previous/current jitter compensation and strict invalid-object rejection.

Evidence: fidelityfx_inputs executes four native 17x3 WARP frames with padded
readback. Independent CPU equations cover the sRGB breakpoint, HDR clamping,
exact retained input bytes, source alpha, a near-depth neighbour with different
motion (proving no dilation), reset/unset/NaN/depth rejection to zero vectors,
nonzero current/previous jitter without vector contamination, and projective
camera depth tags. The GPU debug layer reports zero errors. TAA's twelve-frame
signed-HDR/history suite, motion targets and FidelityFX API lifecycle tests also
pass. Runtime provision, validated SDK dispatch, context/frame retirement,
output conversion, scene insertion and FSR/TAA history switching remain open.


## Owned and validated FidelityFX dispatch frame

D3D12FidelityFXDispatch.h now allocates an owned RGBA16F UAV output and builds the
SDK dispatch from the prepared inputs and retained context. It validates common
device, render dimensions, HDR/infinite-depth context flags, finite near/far/FOV,
subpixel jitter, frame timing, sharpness and caller-supplied world-unit scale.
The combined input/output texture budget remains 256 MiB, excluding the SDK's
own context allocations. Resource descriptions carry the actual native size,
format, usage and imported compute/UAV state. Motion UV scales and clip-to-pixel
jitter signs follow the donor. Delta time is clamped to 1..100 ms; pre-exposure
is one, and no optional exposure/reactivity images are invented.

Factories record nothing. After input preparation, record_fidelityfx_dispatch
checks the command-list device and calls the owned provider once. Successful
output gets a UAV ordering barrier; neither history nor scene colour is published
here. The context and all input/output resources must be retained with the frame
until its producer fence. A provider error poisons the context and does not mark
the frame recorded. Because an SDK can fail after recording commands, the entire
unsubmitted insertion must be discarded; copying its output or falling through
on the same tainted command list is forbidden. The next integration must rebuild
a clean TAA fallback list and manage history/context invalidation explicitly.

Evidence: the native fidelityfx_inputs probe now also validates SDK descriptors
through an explicit callback double. Its callback records a real UAV clear into
the frame output; WARP readback checks every output pixel, GPU states/barriers,
frame/context/runtime ownership to completion, camera/jitter/motion/time parameters
and reset/sharpening flags. A separate failed list records a write and returns an
error, then is abandoned without submission; repeated dispatch and reuse of the
poisoned context are rejected. Invalid camera/timing/jitter inputs are rejected
before calling the provider. Zero debug-layer errors are reported. FidelityFX
lifecycle and twelve-frame native TAA tests also pass. This validates API/resource
plumbing only: the callback does not implement or simulate AMD's FSR algorithm.
Real AMD runtime validation, output conversion/copyback, renderer selection,
provider provisioning and FSR/TAA history switching remain outstanding.


## FidelityFX native-AA output conversion and scene copyback

D3D12FidelityFXOutput.h now creates a command-free owned output pass retaining the
full dispatch/context/input chain, destination texture, descriptor heaps, root
and RGB-only PSO. Its new texture is included in the same 256 MiB input/dispatch/
copyback budget. This pass explicitly requires native-AA dimensions: an enlarged
FSR output cannot be copied into an unchanged guest scene resource. Higher output
resolution still needs the donor's separate landing/consumer rewrite contract.

Recording first copies the retained original RGBA scene input to a fresh output,
then converts the successful SDK linear result into its RGB channels only. RGBA8
uses piecewise linear-to-sRGB encoding with SDR saturation; RGBA16F carries the
provided HDR RGB directly. Original alpha remains bit-exact in either format.
The completed texture is copied back to the scene before its continuation and
the captured scene state is restored. Immutable input/output resources remain
independent of subsequent guest writes. All fullscreen graphics bindings are
set again after SDK execution, including heaps, root, PSO, descriptors, constants,
viewport/scissor, topology and target. The SDK's output UAV is transitioned for
pixel reads, and repeated consumption or failed-dispatch copyback is rejected.

Evidence: fidelityfx_inputs now runs the complete native preparatory/dispatch-
callback/conversion/copyback chain for four 17x3 frames. Independent CPU checks
cover the linear-to-sRGB breakpoint, black/white and >1 SDR saturation. HDR callback
outputs include negative RGB and highlights, proving the copyback pass does not
add a positive-only HDR clamp; this does NOT prove the real FSR algorithm accepts
signed inputs. Both RGBA8 and FP16 source alpha are checked exactly, and guest
copyback equals the retained result byte-for-byte. Replacing the output PSO cache
before submission verifies frame ownership. Failed-provider output never lands.
Four component groups pass with zero GPU debug-layer errors in this probe; all
17 renderer units compile for App, source SHA256
 07e7db712d882f44d320e378a3a2b34b09fda36d102a12356e87959ba903ef16.
The callback records known UAV colours, not an FSR implementation. Live renderer
selection, clean-list TAA fallback, history switching, runtime provisioning and
actual AMD algorithm/image-quality validation remain outstanding.


## Live FidelityFX selection, embedding API and clean-list TAA fallback

RPCS3_D3D12_FSR=1 now opts the renderer into native FSR AA, including existing scene
capture/object motion/jitter prerequisites. It is off by default. The host must
provide its compatible runtime through the versioned C API
rpcs3_core_set_d3d12_fidelityfx_runtime; this core does not search for or install
DLLs. The registration contains four SDK entry addresses and an owner with
retain/release callbacks. Invalid layouts/versions/incomplete callbacks fail
without changing the registry. NULL withdraws it. Generation snapshots and shared
contexts retain previous module owners until their consumers retire; host release
runs outside the registry lock and may reenter the embedding API. Callback fields
are copied before invoking the host. Registration alone does not enable FSR.

At the selected pre-copy boundary the renderer creates a matching context for the
current runtime generation, size, HDR and infinite-depth contract. Unavailable or
failed creation falls back to TAA and is not retried for the same key. A successful
FSR path records fresh depth/motion snapshots, GPU input preparation, SDK dispatch,
output conversion and RGB-only scene copyback on the owned insertion list.
Consecutive submitted FSR frames may reuse internal SDK history only with the
same context incarnation, pinned scene and valid camera. Context/provider changes,
gaps, backend changes or cuts reset it. TAA never follows FSR history. Backend
metadata and jitter samples commit only after actual queue submission. SDK frame
time uses measured scene-start intervals (then the established 1..100 ms clamp).

If any FSR construction/dispatch/output/list step fails, the whole unsubmitted
insertion is discarded and the context is invalidated. A new allocator/list plus
fresh snapshots records the TAA fallback; no failed SDK state, descriptor heap,
resource transition or CPU sealed-frame flag is reused. The jitter plan/sample
is chosen once outside the attempt so fallback does not advance its phase twice.
Local owners keep abandoned lists' resources alive through list destruction;
only completed construction enters storage retention/accounting. Older submitted
frame owners remain tied to the normal producer fence.

Evidence: six native component groups pass. The FidelityFX ABI test validates
registration/withdrawal, generation snapshots, invalid-registration atomicity,
retained context/module leases after withdrawal and reentrant host release. The
GPU probe abandons an SDK callback list after a native UAV write reports failure,
records a real TAA scene pass on a new list, and submits only the valid prefix,
fallback insertion and continuation. Output/alpha readbacks and zero debug-layer
errors confirm the component order and state contract. These callbacks do not
implement AMD FSR. Full renderer App translation-unit compilation is additional
integration evidence, not a full linked core or guest runtime test.
Actual AMD runtime validation, live host provisioning in a linked frontend,
higher-resolution consumer/landing rewrites and guest image quality remain open.


## Official AMD runtime and real hardware execution

Get-FidelityFXRuntime.ps1 now fetches the optional test dependency from the
official SDK v2.4.0 tag archive at
https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/releases/tag/v2.4.0.
It checks pinned archive and DLL hashes, extracts only the two named signed DX12
libraries and AMD license, then validates their Authenticode signer. No installer,
certificate, PATH change, GDK or production DLL search was added. The archive and
binaries stay under the ignored component build directory. Existing verified
files are reused; acquisition/verification of this local cache passed.

Archive SHA256: 27120e3bbe0d0b30213825ad40f19077563f04f04572e252109a392d5fb522cb.
Loader SHA256: e2191d3c0828be45eb8affd4e3ec0378f2293adc345b772a7170edcf3b021ecb.
Upscaler SHA256: aad4fccccb29084a655f9a4f9f613bd22c8c03fb4a0f8840148cc6543b4ccace.
Both Authenticode statuses were Valid, signer Advanced Micro Devices.

Probe-FidelityFXRuntime.ps1 loads these libraries only in its standalone native
process, from absolute paths with restricted dependency search. A physical DX12
adapter is used by default. AMD's query enumerated providers 4.1.2, 3.1.6 and
2.3.4 on Radeon RX 6600M; the production-compatible selector pinned 3.1.6.
Eight 64x32 and eight odd-sized 17x3 native-AA frames ran the real AMD compute
algorithm, followed by our output conversion and scene copyback. Each frame
waited for its producer fence before allocator reuse or owner destruction.
Uniform RGB error was zero across all sixteen frames, alpha was exact and the
D3D12 debug layer reported zero errors. Logs: fidelityfx-real-hardware-final.log
and fidelityfx-real-odd-basic.log under tests/build. These are native fixtures,
not PS3 gameplay, general AA quality, AppContainer or Xbox execution evidence.

The same SDK returned recording success on WARP but execution faulted inside
d3d10warp.dll 10.0.26100.9818, including in a WARP run with GPU-based validation.
The probe captured its exception module/offset stack without a UI or attachment
to another process. The live renderer now detects software adapters and selects
TAA before real SDK context creation. The native WARP capability test covers the
guard. Explicit -UseWarp remains available for isolated diagnostics; it does not
bypass the production fallback policy. Three component regression groups pass,
and all 17 renderer units compile for App (source SHA256
 82bd25ebdabfb00dd28fb6af20f867257034625fc84861df6bb9a473fc625667).

A separate hardware -GpuValidation run remained in its first dispatch with
continued CPU activity. After both basic-debug-layer fixtures passed, that optional
instrumented diagnostic was deliberately canceled; it did NOT pass and is not
counted as completed GPU-based validation. Its log remains fidelityfx-real-odd.log.
Real host provisioning in a linked core/frontend and guest image-quality tests
remain open, as do other donor capabilities already listed in this document.


## Explicit FidelityFX versions and full-scene compatibility padding

RPCS3_D3D12_FSR_VERSION now recovers the donor's explicit provider selection.
The default remains 3.1.; 4., 4.1., 2.3. or an exact numeric version can be
requested at renderer initialization. Selection compares numeric components and
chooses the highest matching returned provider; 3.1 does not match 3.10, and an
unavailable requested family cannot silently pick another family. Malformed,
overflowed or overlong requests fail before querying. Only plain numeric provider
names are admitted; driver-tagged names are not implicitly substituted. The
selected version ID is pinned by the existing override descriptor. Unsupported
runtime/device or creation/dispatch failures retain the established TAA fallback.
Probe-FidelityFXRuntime.ps1 accepts the same -VersionPrefix for real verification.

Real FSR 4.1.2 testing exposed behavior missed by success return codes and the
basic debug layer: 64x64 and 96x96 returned black across the scene; odd 129x64,
128x65 and 129x65 left exactly the last column/row black. A larger context capacity
alone did not fix it. FSR 2.3.4 also failed the unchanged uniform-colour tolerance
in one 64x32 frame. None of those failed diagnostics is counted as a pass.

For native-AA FSR 2 and ML-family providers the wrapper now uses an even SDK
canvas of at least 128x128. D3D12FidelityFXPadding.h fills that canvas by clamping
colour/depth/motion coordinates at the original scene edges. It does not discard
any original scene pixel, resize the guest target or leave a native edge unfiltered.
Motion UV is converted from logical to SDK dimensions while preserving pixel
motion; SDK pixel jitter is unchanged. Vertical FOV accounts for the extended
viewport height. SDK output is filtered at the compatible size and the output
shader reads the original rectangle back into a logical-size RGBA copy. Source
alpha remains exact. FSR 3.1 retains its already verified direct-size path.

The padding pass has command-free creation, fresh owned linear/depth/motion
textures and descriptors, cached per-device PSOs, explicit compute/pixel/target
state transitions and frame-fence ownership. Its allocation footprints are included
in the existing combined 256 MiB frame budget. Failure still discards the complete
unsubmitted insertion before constructing fresh TAA commands. Higher-resolution
landing remains a separate unresolved contract; padding here is native-AA only.

Evidence: WARP readbacks verify every padded pixel on 18x4 and 128x128 canvases
from a 17x3 scene, including edge/corner replication, exact depth/NaN copying,
linear colour, original alpha ownership, unchanged depth tags and pixel-equivalent
nonzero motion. Three component groups pass with zero debug-layer errors. The
real AMD 4.1.2 provider passes eight-frame fixtures at 17x3, 64x32, 64x64, 129x65
and 320x180 after padding, all with zero uniform RGB error and exact alpha. A
129x65 two-axis gradient fixture also passes all eight frames with max RGB error
1, proving logical coordinates survived the extended canvas/crop in that fixture.
Real FSR 2.3.4 now passes 64x32, and default FSR 3.1.6 still passes 17x3. Each real
probe reports zero basic debug-layer errors. These fixtures do not prove general
ML/temporal image quality, guest camera semantics or packaged/Xbox execution.

Final checkpoint for this stage: all five selected component groups (FidelityFX
API, GPU inputs/padding/output, temporal AA, HDR and spatial filters) pass. All
17 renderer units compile for App, source SHA256
 e1e24a7a121284ace11550b51b301615fbb3240232787fe32b0c15721a8874ce.
The optional hardware GPU-based-validation cancellation recorded in the prior
section remains a separate incomplete diagnostic, not a pass or a dependency
of these basic-debug-layer SDK fixtures.


## Native motion-blur reconstruction component

D3D12MotionBlur.h and postprocess/rsx_mblur.h now adapt the donor's four fullscreen
passes: row maximum, tile maximum, neighbour maximum and depth-aware 16-tap gather.
The separable reduction preserves the earliest longest vector, including partial
edge tiles; it avoids a KxK shader search per output pixel. Tile size is the donor's
height percentage clamped to 4..128. Explicit title strength and shutter produce
strength * 7/8 * shutter * 1/2 in pixel space; wall-clock frame time is not used.

Creation validates settings, device, shapes, supported RGBA8/16F, RG16F velocity
and optional R32 depth. Fresh source copy, RGB result and three velocity textures
share a 256 MiB allocation budget. Each frame pins inputs, descriptors, root and
PSOs before recording. Source state is restored to pixel-readable; the immutable
copy and each output stay pixel-readable. The RGB-only gather starts from copied
RGBA, preserving exact alpha and signed FP16 RGB. Cuts/zero gain produce identity.
Invalid velocity does not become invented camera motion by default: camera-only
fallback requires an explicit setting because a resolved field's rejected object
pixels must not be confused with uncovered background. Non-finite/out-of-range
depth uses a conservative far value rather than poisoning gather weights.

This is not live guest blur activation. The donor replaces an explicitly named
camera-blur fragment pass, consuming its unit-0 scene copy, unit-1 depth and title
constant strength; it does not add another blur at arbitrary presentation time.
RPCS3 still needs named-pass identification, exact source/target/depth matching,
replaceable command ownership, prefix-local claims and original-draw fallback.
Applying it blindly to the last display copy would double a title's existing blur
and is not an implementation of that donor contract. Reverse-depth applicability
and per-title strength/shutter semantics also remain open.

Evidence: Run-ReuseTests.ps1 -Targets motion_blur executes seven native WARP
frames with padded readback. A CPU KxK oracle checks tile reduction and first-win
opposite-vector ties; a separate neighbour oracle checks the 3x3 maximum. Tests
verify partial tiles, K-length clamps, camera-only vectors, a blurred impulse,
cut/zero/unset identity, exact alpha, signed HDR, NaN depth and frame-owned PSOs
surviving cache replacement. GPU debug-layer errors are zero. Temporal AA and
motion-target regressions pass. All 17 renderer units compile for App, source
SHA256 7b1dba20b2e9beb2bb957c7461373e2772dcb6565d3c45d526754280fcbccc43.
No guest blur replacement, final core link, gameplay or Xbox validation is claimed.


## Replaceable isolated command intervals

Command segments now support one optional replacement of the closed interval
between two adjacent split boundaries, alongside the existing after-boundary
insertion. The plan must identify both the original command-list COM object and
its globally unique recording incarnation. Reusing boundary numbers, or Reset on
the same COM object, cannot make an old plan valid for a new recording. Counter
exhaustion refuses a split rather than wrapping an identifier.

All interval, identity, alias and owner-capacity checks run before queue execution.
Without an accepted replacement, ordinary submission executes the original pass.
With one, only that interval is exchanged; prefix, optional insertion and tail
remain ordered in one ExecuteCommandLists call. Original and alternative owners
remain retained through the existing fence lifecycle, with capacity for 64 split
segments plus one insertion and one replacement. Resource-storage submission
forwards this optional plan and records the submission epoch once.

Native WARP evidence: replacing a pass changes the observed value from 22 to 99
and suppresses its independent side effect; fallback preserves both original
writes. Invalid/nonadjacent intervals, aliases, missing original identity, zero
incarnation and a stale plan after Reset on the same COM object are rejected
before execution. The 64-boundary case submits and retains all 66 owners. The
command_segments, batch, temporal_aa, temporal_depth and fidelityfx_inputs groups
all pass. All 17 renderer units compile for App; source SHA256
fea6b0f558489d893d442259bb390c42bd3081bb8cc3f7b873eba9a36d39d6ae.
Logs: tests/build/pass-replacement-final-tests.log and
 tests/build/pass-replacement-renderer-build.log.

This completes replacement ownership infrastructure, not live motion-blur
activation. Named guest fragment-pass identification, exact inputs/target matching
and prefix-local motion capture still need integration before a blur replacement
can be selected. No final core link, gameplay or Xbox validation is claimed.


## Motion blur into the original guest destination

create_motion_blur now accepts an optional distinct destination and its incoming
state. Its format, size, device, single-sample shape and render-target capability
must match the scene contract; aliases with source, depth or velocity and invalid
destination states are rejected before commands are recorded. Creation remains
command-free and retains the destination alongside all other frame owners.

The source is copied only to the immutable gather input. The original destination
is never initialized from source RGBA: the four-pass filter writes its RGB through
the existing RGB-only PSO, preserving the destination's own alpha. It returns that
destination to its supplied RENDER_TARGET, PIXEL_SHADER_RESOURCE or GENERIC_READ
state. The separate-output mode retains its original source-alpha semantics.
Borrowed destination memory is not charged as a fresh allocation; the immutable
input and three reductions remain included in the 256 MiB allocation budget.

The native fixture now runs ten WARP frames. Separate RGBA8 and signed HDR targets
start with RGB and alpha deliberately different from the source. Readbacks prove
filtered RGB equality with the separate-output path and exact destination alpha;
a cut copies source RGB while still preserving destination alpha. All three
supported incoming states are exercised. A real four-pass blur is also submitted
as a command-interval replacement: the original list's poison RGBA clear is not
executed, while the replacement produces filtered RGB with the original alpha.
Alias/state rejection and the existing tile/gather cases pass. Both motion_blur
and command_segments targets pass, with the blur fixture reporting debug=1,
errors=0. Log: tests/build/motion-blur-destination-tests.log.

All 17 renderer units compile for App; source SHA256
 ae6f7609d08313e5d87aafff0db6557127157c011dca718aefbcf7173e20c74d.
Log: tests/build/motion-blur-destination-renderer.log. Live named-pass selection
and capture are still pending; this does not establish guest gameplay behavior.
For that next integration, donor fp_addr is the raw shader_program command word
(offset plus location bits), not RPCS3's shader-cache ID or its analysed program
start offset. RSXThread::prefetch_fragment_program can advance the latter past
leading instructions, so using current_fragment_program.offset as the raw donor
identifier would silently select a different address in those cases.

## Material and lighting conversion regressions (2026-12-08)

The native fragment helpers now use the shared RSX/GLSL lane ordering for
normalized 8/16-bit packing: x occupies the low bits, w is independent of z,
and signed unpacking sign-extends each lane. Half-register writes use explicit
nearest-even float16 rounding on all four lanes; the previous HLSL fallback
clamped x four times and left y/z/w untouched. The vector implementation avoids
expanding nested scalar conversion branches at every half-register write.

Fragment samplers with nearest, linear or convolution minification disable
mip selection rather than merely choosing point interpolation between mips.
Mipmapped filters retain their guest LOD range, limited to the available levels.
Vertex sampler behavior is unchanged. Diagnostic compressed readbacks report
pixel height separately from the number of storage rows.

`d3d12_texel_conversion_test` checks GPU output against independent CPU
references: 1,232 packing/half cases and 2,471 texel/remap/LOD cases (including
six distinct-mip sampler cases). Negative controls `--unpatched-packing`,
`--unpatched-half` and `--unpatched-lod` reproduce the respective mismatches.
These component passes do not establish visual parity. Ground Zeroes menu and
mission captures still require comparison with the supplied references; do not
classify a nonblack frame as corrected lighting or as a performance pass.

## Opaque host display transfer (2026-12-08)

Display RGB and guest alpha serve different purposes. Ground Zeroes' approved
BGRA targets contain the complete scene but use low alpha as guest ROP/scratch
data. Passing that channel to a PNG or host compositor made the scene transparent
while preserving parts of the HUD. `display_component_mapping` now forces one
only for the presentation copy's alpha; it does not rewrite guest resources,
change RGB/gamma, or depend on a game ID. Both GPU publication and CPU readback
receive that opaque snapshot. Bilinear output, staged high-quality scaling and
HDR input mapping share the rule; internal postprocessing keeps its own alpha
contract.

Six GPU regression cases cover zero, 8/255 and full guest alpha, with canonical
render-target RGB and guest ARGB byte layouts. `--unpatched-display` fails the
zero-alpha case. The script-only `dump_presentation` request records source and
output after the same producer submission, avoiding comparisons between
animation frames. `scripts/diagnostics/compare_presentation.py` requires exact
RGB equality and output alpha=255 for same-size SDR frames; its unit tests reject
transparent output and a one-bit RGB difference. Menu/gameplay evidence belongs
in the run report, not inferred from a nonblack-frame check.

## Selective reuse from rpcs3_uwp_complete (2026-12-12)

Integrated in the requested order without importing the donor's renderer,
allocator wrapper, scheduler, compiler or frontend:

1. Fragment anisotropy now selects an anisotropic D3D12 filter for linear
   min/mag lookups, clamps the requested level to 16 and preserves comparison
   reduction. Point-filtered guest data remains point-filtered; vertex behavior
   and the existing LOD policy remain intact.
2. The CPU descriptor cache in D3D12SamplerBank.h extends the existing binding
   cache with 64 reusable views and samplers in spare slots of the same CPU
   heaps. Views key on resource identity and the complete SRV description,
   including remapping/mips/layers. View ownership is capped conservatively at
   64 MiB through the existing cache_budget policy. Evicting a CPU source never
   overwrites a GPU-visible bank; recorded_objects retains in-flight resources.
3. Large uploads (256 KiB through 64 MiB) can use the shared uploader's
   supports_byteswap/require_swap contract and a compute byte-swap pass. Guest
   pitch, border, swizzle and format decoding remain in the common uploader.
   Depth expansion and small uploads preserve the CPU path. The pass lives in
   the existing alias pipeline cache, uses the existing upload ring and grows
   a per-frame scratch buffer with reserve_buffer and fenced recorded ownership.
   No second texture allocator, D3D12MA integration or queue scheduler was added.
4. Ten arithmetic shader operations now have one canonical expression table in
   Program/ShaderFunctionExpressions.h, consumed by both GLSLCommon and the
   native HLSL emitter. FUNCTION moved unchanged to a lightweight shared header.
   HLSL keeps its binding/sampling/coordinate adapters and existing DXBC/PSO
   caches. This is arithmetic translation sharing, not a new GLSL/SPIR-V/HLSL
   compiler route; the donor's incomplete interpreter was not imported.

Verification: reuse-final-gpu.log under build-native-d3d12 reports debug=1,
1,232 packing/half cases, 2,482 texel/remap/filter/display cases, 80 shared-math
cases and two compute readback/growth cases. Descriptor scenarios reused 818
views and 2,470 samplers while retaining the expected pixels. Full app,
import-check and gameplay targets build; native_pso_library.py passed both
isolated integration modes. These checks do not establish Xbox hardware support,
installed UWP activation, a lighting fix or a measured frame-rate improvement.

The isolated Limbo smoke run completed normally (130 seconds after emulation
started, 7,477 presented frames, no renderer errors). Menu and moving gameplay
were visually inspected in reuse-gameplay/20261212-182809-f1680b87. It reused a
warm profile/cache and was not an A/B performance comparison. Consolidated
scope and evidence: build-native-d3d12/reuse-review.json. No package was installed.


2026-12-13 performance work (God of War Ascension demo reference):

* Host GPU label handling follows the existing Allow Host GPU Labels setting.
  The explicit enabled path retains its conservative fence-before-label write.
* Expanded D24 UNORM readback packing uses baseline SSE2 on x64. Double
  arithmetic preserves the scalar 24-bit rounding result; tails remain scalar.
* Guest CPU writes invalidate converted contents while retaining the bounded
  feedback/depth/half conversion allocations for reuse on the same GPU queue.
* Pipeline equality and hashing use actual state fields, excluding SDK padding.
  Guest polygon-offset inputs remain available for diagnostics; the key uses
  the effective rasterizer bias. Inputs quantizing to the same bias share a PSO.
  Persistent PSO hashing canonicalizes blend/stencil descriptor padding too.
* Optional renderer timing separates surface downloads from depth packing.
  sample_thread_cpu.py reads host CPU times only in the specified isolated
  process; it does not suspend threads or read guest memory.

The depth-packing reference test checks 1,048,579 samples, unaligned buffers,
small sizes and tails. Pipeline-key tests poison descriptor padding and check
10,000 distinct states, quantized-bias equivalence and effective-bias changes.
GPU alias tests cover stale-content invalidation with allocation reuse and
changed output pixels. These tests do not establish 30 FPS gameplay or Xbox
hardware performance. The MLAA patch in scripts/diagnostics/patches remains a
separate title compatibility workaround, not a generic renderer optimization.

Surface downloads also reuse the existing READBACK heap when the synchronous
download fits; larger images retain the allocation fallback. Conversion caches
are invalidated only for surfaces overlapping a CPU write. Surface restoration
shares the existing MSAA pipeline cache and restores dense stencil images with
one depth pass plus at most eight masked bit passes. Sparse images retain the
smaller per-value path. GPU tests compare all 256 stencil values and changed
per-sample depth after PSO reuse, with D24S8/D32S8 and 1x/2x/4x sampling.
Optional renderer-restores.csv records the actual restore draw counts.
Native D24 and D32F readbacks now pack their guest Z24 bitfields with SSE2
integer operations too. Four-byte stencil words are compacted sixteen samples
at a time; one-byte stencils copy directly and other native layouts keep the
scalar extraction. Randomized bitwise reference tests cover all three stencil
strides, unaligned buffers and tails without changing guest encoding.
