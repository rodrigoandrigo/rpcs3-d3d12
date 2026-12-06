# FidelityFX API declarations

Copied from ps3recomp-test-gfx-all-2/libs/video/rsxcore/ffx. AMD's MIT notices
are retained in each header. These declarations do not include the runtime DLLs
or an implementation of FSR. The only local header adaptation permits the
consumer to override FFX_API_ENTRY so callback-only use does not export unresolved
SDK functions from the RPCS3 core. No static FidelityFX linkage or DLL search is
introduced. The host must retain and supply an owned, compatible runtime.
