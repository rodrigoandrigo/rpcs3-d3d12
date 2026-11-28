#pragma once

// D3D12 device-removal diagnostics for the embedded experimental renderer,
// transplanted from the ps3recomp RSX D3D12 backend (rsx_d3d12_backend.c
// check_device / dred_report / dred_list / dred_mark / removed_reason_text).
//
// On the first observed device removal this dumps the removal reason in text,
// the DRED auto-breadcrumb command history around the last completed op, and
// the recorded page-fault allocation. Command-list markers (SetMarker with a
// packed metadata-2 string) are emitted at draw time so the history is
// readable; matches PIX's WinPixEventRuntime form.
//
// Knob adaptation: the backend enabled all of this through the D3D12_DRED /
// D3D12_DRED1 environment variables; UWP sessions have no environment, so the
// RPCS3 equivalent is g_cfg.video.debug_output.

#include "D3D12Utils.h"

namespace d3d12
{
	namespace diagnostics
	{
		// One-time debug-lifetime setup: DRED auto-breadcrumbs and page faults.
		// Cheap; fails silently where the interface is unavailable.
		void setup(ID3D12Device* device);

		// Non-throwing GetDeviceRemovedReason check. Returns early when the
		// device works; the first removal logs the reason, the DRED report and
		// where it was seen, once per removal.
		void check_device(ID3D12Device* device, const char* where);

		// Whether draw-time SetMarker breadcrumbs are being emitted.
		bool active();

		// SetMarker breadcrumb with readable text; no-op unless active().
		void mark(ID3D12GraphicsCommandList* command_list, const char* text);

		// Forget the logged removal (a restarted renderer means a new device).
		void reset() noexcept;
	}
}
