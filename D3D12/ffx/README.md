# FidelityFX API declarations

Copied from ps3recomp-test-gfx-all-2/libs/video/rsxcore/ffx. AMD's MIT notices
are retained in each header. These declarations do not include the runtime DLLs
or an implementation of FSR. The only local header adaptation permits the
consumer to override FFX_API_ENTRY so callback-only use does not export unresolved
SDK functions from the RPCS3 core. No static FidelityFX linkage or DLL search is
introduced. The host must retain and supply an owned, compatible runtime.


For isolated real-runtime verification, use tests/Get-FidelityFXRuntime.ps1 and
then tests/Probe-FidelityFXRuntime.ps1 -RuntimeDirectory <verified directory>.
The default probe uses a physical adapter; -Width 17 -Height 3 exercises odd
sizes. -GpuValidation is a separate, potentially expensive optional diagnostic.
-UseWarp is diagnostic only: SDK 2.4 / FSR 3.1.6 faulted in the tested WARP driver,
so the production renderer falls back to TAA on software adapters. See PORTING.md
for exact fixture results and evidence boundaries. Runtime binaries are not
bundled with the core and remain outside source under tests/build.

Provider selection is explicit: the renderer defaults to 3.1.; set
RPCS3_D3D12_FSR_VERSION=4.1. (or 2.3.) with RPCS3_D3D12_FSR=1 to request another
available family. The probe accepts -VersionPrefix 4.1. and -Gradient.
The wrapper pads native-AA FSR 2/ML inputs with edge replication and converts
motion UV while preserving pixel displacement, then reads back the logical
rectangle with exact source alpha. Higher-resolution landing is separate.
See PORTING.md for real 2.3.4 / 3.1.6 / 4.1.2 fixture results and limits.
