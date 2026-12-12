#ifdef _MSC_VER
#include "stdafx.h"
#include "stdafx_d3d12.h"
#include "D3D12DRED.h"
#include "D3D12Failure.h"
#include "Emu/system_config.h"
#include <util/logs.hpp>
#include <windows.h>
#include <atomic>
#include <cstring>
#include <mutex>
#include <d3d12sdklayers.h>

extern PFN_D3D12_GET_DEBUG_INTERFACE wrapD3D12GetDebugInterface;

namespace d3d12
{
	namespace diagnostics
	{
		namespace
		{
			// One device removal is reported once; reset() clears it.
			std::atomic<bool> s_reported{false};
            std::mutex s_device_mutex;
            Microsoft::WRL::ComPtr<ID3D12Device> s_device;

			const char* removed_reason_text(HRESULT rr)
			{
				switch (static_cast<unsigned long>(rr))
				{
				case 0x887A0006ul: return "the GPU stopped responding and the driver was reset (DXGI_ERROR_DEVICE_HUNG)";
				case 0x887A0005ul: return "the GPU was removed or its driver changed (DXGI_ERROR_DEVICE_REMOVED)";
				case 0x887A0007ul: return "the device was reset after a bad command (DXGI_ERROR_DEVICE_RESET)";
				case 0x887A0020ul: return "an internal driver error (DXGI_ERROR_DRIVER_INTERNAL_ERROR)";
				case 0x8007000Eul: return "the GPU ran out of memory (E_OUTOFMEMORY)";
				default: return "an unknown reason";
				}
			}

			const char* breadcrumb_op_name(u32 op)
			{
				switch (op)
				{
				case D3D12_AUTO_BREADCRUMB_OP_SETMARKER: return "SETMARKER";
				case D3D12_AUTO_BREADCRUMB_OP_BEGINEVENT: return "BEGINEVENT";
				case D3D12_AUTO_BREADCRUMB_OP_ENDEVENT: return "ENDEVENT";
				case D3D12_AUTO_BREADCRUMB_OP_DRAWINSTANCED: return "DRAWINSTANCED";
				case D3D12_AUTO_BREADCRUMB_OP_DRAWINDEXEDINSTANCED: return "DRAWINDEXEDINSTANCED";
				case D3D12_AUTO_BREADCRUMB_OP_EXECUTEINDIRECT: return "EXECUTEINDIRECT";
				case D3D12_AUTO_BREADCRUMB_OP_DISPATCH: return "DISPATCH";
				case D3D12_AUTO_BREADCRUMB_OP_COPYBUFFERREGION: return "COPYBUFFERREGION";
				case D3D12_AUTO_BREADCRUMB_OP_COPYTEXTUREREGION: return "COPYTEXTUREREGION";
				case D3D12_AUTO_BREADCRUMB_OP_COPYRESOURCE: return "COPYRESOURCE";
				case D3D12_AUTO_BREADCRUMB_OP_COPYTILES: return "COPYTILES";
				case D3D12_AUTO_BREADCRUMB_OP_RESOLVESUBRESOURCE: return "RESOLVESUBRESOURCE";
				case D3D12_AUTO_BREADCRUMB_OP_CLEARRENDERTARGETVIEW: return "CLEARRENDERTARGETVIEW";
				case D3D12_AUTO_BREADCRUMB_OP_CLEARUNORDEREDACCESSVIEW: return "CLEARUNORDEREDACCESSVIEW";
				case D3D12_AUTO_BREADCRUMB_OP_CLEARDEPTHSTENCILVIEW: return "CLEARDEPTHSTENCILVIEW";
				case D3D12_AUTO_BREADCRUMB_OP_RESOURCEBARRIER: return "RESOURCEBARRIER";
				default: return "op";
				}
			}

			// The DRED breadcrumbs' text is a marker event WinPixEventRuntime
			// stores: a SetMarker op with the text packed eight bytes a word, as
			// dred_mark below writes it. Pulls the text of op k, or null.
			struct op_texts
			{
				const D3D12_DRED_BREADCRUMB_CONTEXT* ctx = nullptr;
				u32 count = 0;

				const wchar_t* text_at(u32 op) const
				{
					for (u32 i = 0; i < count; i++)
					{
						if (ctx[i].BreadcrumbIndex == op)
							return ctx[i].pContextString;
					}
					return nullptr;
				}
			};

			void dred_list_log(const void* list, u32 count, const UINT* lastp,
				const D3D12_AUTO_BREADCRUMB_OP* hist, const op_texts& texts)
			{
				const u32 last = lastp ? *lastp : 0;
				rsx_log.always()("[DRED] list %p: %u ops, last completed %u, %u markers", list, count, last, texts.count);

				// What the list did before it stopped.
				u32 draws = 0, clears = 0, copies = 0, barriers = 0;
				for (u32 k = 0; k < last && k < count; k++)
				{
					const u32 op = static_cast<u32>(hist[k]);
					if (op == D3D12_AUTO_BREADCRUMB_OP_DRAWINSTANCED || op == D3D12_AUTO_BREADCRUMB_OP_DRAWINDEXEDINSTANCED)
						draws++;
					else if (op >= D3D12_AUTO_BREADCRUMB_OP_CLEARRENDERTARGETVIEW && op <= D3D12_AUTO_BREADCRUMB_OP_CLEARDEPTHSTENCILVIEW)
						clears++;
					else if (op >= D3D12_AUTO_BREADCRUMB_OP_COPYBUFFERREGION && op <= D3D12_AUTO_BREADCRUMB_OP_COPYTILES)
						copies++;
					else if (op == D3D12_AUTO_BREADCRUMB_OP_RESOURCEBARRIER)
						barriers++;
				}
				rsx_log.always()("[DRED]   done before it: %u draws, %u clears, %u copies, %u barriers", draws, clears, copies, barriers);

				// The GPU works on several draws at once: the first one not done is
				// where it stopped, or a draw or two after it.
				const u32 a = last > 16 ? last - 16 : 0;
				const u32 b = last + 24 < count ? last + 24 : count;
				for (u32 k = a; k < b; k++)
				{
					const u32 op = static_cast<u32>(hist[k]);
					if (const wchar_t* t = texts.text_at(k))
					{
						// fmt_class_string<const wchar_t*> prints wide text as UTF-8.
						rsx_log.always()("[DRED]   %s%5u %s: %s", k == last ? ">>" : "  ", k, breadcrumb_op_name(op), t);
					}
					else
					{
						rsx_log.always()("[DRED]   %s%5u %s", k == last ? ">>" : "  ", k, breadcrumb_op_name(op));
					}
				}
			}

			void dred_page_faults(const D3D12_DRED_PAGE_FAULT_OUTPUT& po)
			{
				if (po.PageFaultVA)
					rsx_log.always()("[DRED] page fault VA 0x%016llx", po.PageFaultVA);
				else
					rsx_log.always()("[DRED] page fault VA 0x0 (none recorded)");

				for (auto* a = po.pHeadExistingAllocationNode; a; a = a->pNext)
					rsx_log.always()("[DRED]   existing alloc type %d %s", static_cast<int>(a->AllocationType), a->ObjectNameA ? a->ObjectNameA : "");
				for (auto* a = po.pHeadRecentFreedAllocationNode; a; a = a->pNext)
					rsx_log.always()("[DRED]   freed alloc type %d %s", static_cast<int>(a->AllocationType), a->ObjectNameA ? a->ObjectNameA : "");
			}
		}

		void report(ID3D12Device* device)
		{
			if (!device)
				return;

			const HRESULT rr = device->GetDeviceRemovedReason();
			if (rr == S_OK)
				return;
			rsx_log.always()("[DRED] device removed: reason 0x%08x (%s)", static_cast<u32>(rr), removed_reason_text(rr));

			ComPtr<ID3D12DeviceRemovedExtendedData> dred;
			if (FAILED(device->QueryInterface(IID_PPV_ARGS(dred.GetAddressOf()))) || !dred)
			{
				rsx_log.always()("[DRED] no DRED interface");
				return;
			}

			bool listed = false;
			{
				// DRED 1.2 records the markers' text too.
				ComPtr<ID3D12DeviceRemovedExtendedData1> dred1;
				if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(dred1.GetAddressOf()))) && dred1)
				{
					D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 bo1{};
					if (SUCCEEDED(dred1->GetAutoBreadcrumbsOutput1(&bo1)) && bo1.pHeadAutoBreadcrumbNode)
					{
						listed = true;
						rsx_log.always()("[DRED] version 1.2 output");
						for (auto* n = bo1.pHeadAutoBreadcrumbNode; n; n = n->pNext)
						{
							const op_texts texts{n->pBreadcrumbContexts, n->BreadcrumbContextsCount};
							dred_list_log(static_cast<const void*>(n->pCommandList), n->BreadcrumbCount,
								n->pLastBreadcrumbValue, n->pCommandHistory, texts);
						}
					}
				}
			}

			if (!listed)
			{
				D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT bo{};
				if (SUCCEEDED(dred->GetAutoBreadcrumbsOutput(&bo)) && bo.pHeadAutoBreadcrumbNode)
				{
					rsx_log.always()("[DRED] version 1.0 output");
					for (auto* n = bo.pHeadAutoBreadcrumbNode; n; n = n->pNext)
					{
						const op_texts texts{};
						dred_list_log(static_cast<const void*>(n->pCommandList), n->BreadcrumbCount,
							n->pLastBreadcrumbValue, n->pCommandHistory, texts);
					}
				}
			}

			D3D12_DRED_PAGE_FAULT_OUTPUT po{};
			if (SUCCEEDED(dred->GetPageFaultAllocationOutput(&po)))
			{
				dred_page_faults(po);
			}
		}

		void check_device(ID3D12Device* device, const char* where)
		{
			if (!device || s_reported)
				return;
			const HRESULT rr = device->GetDeviceRemovedReason();
			if (rr == S_OK)
				return;
            if(s_reported.exchange(true))return;
            runtime::native_removed_reason=static_cast<unsigned>(rr);
            runtime::last_error=static_cast<unsigned>(rr);
			rsx_log.always()("the D3D12 graphics device was lost (seen at %s): %s, 0x%08x. Nothing more can be drawn;"
				" the game needs a restart.", where, removed_reason_text(rr), static_cast<u32>(rr));
			report(device);
		}

		bool active()
		{
			// The backend's knob was D3D12_DRED=1; here the same switch is
			// g_cfg.video.debug_output.
            return true; // Breadcrumbs are useful even without the debug layer.
		}

		void mark(ID3D12GraphicsCommandList* command_list, const char* text)
		{
			if (!active() || !command_list || !text)
				return;

			// DRED keeps a marker's text in the form WinPixEventRuntime gave
			// SetMarker (metadata 2), not a plain string: a SetMarker event with no
			// arguments (type 8 at bit 10, no timestamp), a colour, then the text
			// as an ANSI string (chunk size 8 at bit 55, ANSI at bit 54) packed
			// eight bytes a word, its zero byte included.
			const usz n = std::min<usz>(std::strlen(text), 255);
			u64 q[3 + 256 / 8] = {}; // 3 header words + 32 text words, zeroed
			q[0] = 0x008ull << 10;
			q[1] = 0xFF4080C0ull;
			q[2] = (8ull << 55) | (1ull << 54);
			u8* bytes = reinterpret_cast<u8*>(&q[3]);
			std::memcpy(bytes, text, n); // n+1 bytes with the zero byte, all zeroed above
			const u32 words = 3 + static_cast<u32>((n + 7) / 8);
			command_list->SetMarker(2, q, words * 8u);
		}

		void setup(ID3D12Device* /*device*/)
		{
			if (!active())
				return;

			// DRED enablement goes through the debug interface, as the backend does
			// through its settings node; auto breadcrumbs + page fault.
			ID3D12DeviceRemovedExtendedDataSettings* settings = nullptr;
            if (FAILED(D3D12GetDebugInterface(__uuidof(ID3D12DeviceRemovedExtendedDataSettings), reinterpret_cast<void**>(&settings))) || !settings)
				return;
			settings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
			settings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
			settings->Release();
		}

		void reset() noexcept
		{
			s_reported = false;
		}
        void bind_device(ID3D12Device* device){std::lock_guard lock(s_device_mutex);s_device=device;runtime::native_probe=+[](const char* where){return static_cast<unsigned>(check_bound_device(where));};}
        void unbind_device(ID3D12Device* device){std::lock_guard lock(s_device_mutex);if(s_device.Get()==device)s_device.Reset();}
        HRESULT check_bound_device(const char* where)
        {
            Microsoft::WRL::ComPtr<ID3D12Device> device;
            {std::lock_guard lock(s_device_mutex);device=s_device;}
            if(!device)return S_OK;
            const auto hr=device->GetDeviceRemovedReason();
            if(FAILED(hr))check_device(device.Get(),where);
            Microsoft::WRL::ComPtr<ID3D12InfoQueue> messages;
            if(SUCCEEDED(device.As(&messages)))
            {
                const auto count=messages->GetNumStoredMessages();
                for(UINT64 i=count>64?count-64:0;i<count;++i)
                {
                    SIZE_T size=0;messages->GetMessage(i,nullptr,&size);
                    std::vector<std::byte> bytes(size);
                    auto* message=reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
                    if(size&&SUCCEEDED(messages->GetMessage(i,message,&size)))
                        rsx_log.error("D3D12 validation at %s [%u, severity %u]: %s",where,u32(message->ID),u32(message->Severity),message->pDescription);
                }
                if(!count)rsx_log.notice("D3D12 validation at %s: driver returned no validation messages",where);
            }
            else rsx_log.notice("D3D12 validation at %s: ID3D12InfoQueue unavailable",where);
            return hr;
        }
	}
}
#endif
