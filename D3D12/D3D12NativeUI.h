#pragma once
#include "D3D12UwpPresentation.h"
#include <memory>
#include <string>
namespace rsx
{
	class thread;
}
class GSFrameBase;
struct ID3D11DeviceContext;
struct ID3D11RenderTargetView;
namespace d3d12::host {class renderer;}
namespace d3d12::ui
{
	struct snapshot;
	struct session;
	std::shared_ptr<session> create();
	std::shared_ptr<snapshot> capture(session&, rsx::thread&, unsigned width, unsigned height);
	// Owned CPU readbacks only: guest surfaces and their GPU recording are untouched.
	void deliver(session&, std::shared_ptr<snapshot>, cpu_frame&&, GSFrameBase&);
	void refresh(session&, rsx::thread&, GSFrameBase&);
	void checkpoint(session&, rsx::thread&, const std::string&);
    void render_gpu(host::renderer&, ID3D11DeviceContext*, ID3D11RenderTargetView*, std::shared_ptr<snapshot>);
} // namespace d3d12::ui
