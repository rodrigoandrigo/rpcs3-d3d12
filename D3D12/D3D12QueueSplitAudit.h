// Optional same-queue preflight for ordered split barriers in managed lists.
#pragma once

#include "D3D12ResourceStates.h"

#include <algorithm>
#include <vector>

namespace d3d12::barriers
{
	class queue_split_audit
	{
		struct pending
		{
			Microsoft::WRL::ComPtr<ID3D12Resource> owner;
			resource::split transition;
		};
		std::vector<pending> m_pending;
		ID3D12CommandQueue* m_queue = nullptr; // fixed renderer queue, not a global cross-queue state cache
		bool m_unverified = false;

	public:
		explicit queue_split_audit(ID3D12CommandQueue* queue) : m_queue(queue) {}

		// Only called immediately before the Execute of this exact list order.
		// A failed preflight must not advance the lifetime or state ledger.
		void before_submit(ID3D12CommandQueue* queue, ID3D12GraphicsCommandList* const* lists, UINT count)
		{
			if (queue != m_queue)
				return; // no queue ownership proof; never infer a match here

			auto next = m_pending;
			bool unverified = m_unverified;
			for (UINT i = 0; i < count; ++i)
			{
				const auto state = find(lists[i]);
				if (!state)
					continue;
				if (state->invalid_recording)
					throw std::runtime_error("D3D12 submission contains a list invalidated by barrier preflight");
				if (unverified || state->opaque_state)
				{
					unverified = true;
					// An external SDK could have changed transitions. Don't
					// guess completion or release the already pending owners.
					continue;
				}
				for (const auto& event : state->split_events)
				{
					const auto& edge = event.transition;
					const auto match = std::find_if(next.begin(), next.end(), [&](const pending& item)
					{
						return item.owner.Get() == event.owner &&
							edge.first < item.transition.end && item.transition.first < edge.end;
					});
					if (event.begin)
					{
						if (match != next.end())
							throw std::runtime_error("D3D12 submitted split BEGIN overlaps a pending same-queue split");
						if (next.size() >= 256)
							throw std::runtime_error("D3D12 same-queue split audit capacity exceeded");
						next.push_back({event.owner, edge});
					}
					else if (match != next.end())
					{
						const auto& old = match->transition;
						if (edge.selector != old.selector || edge.before != old.before || edge.after != old.after)
							throw std::runtime_error("D3D12 submitted split END disagrees with known same-queue BEGIN");
						next.erase(match);
					}
					else
					{
						// BEGIN could have been produced outside these managed
						// batches. From here this observer has no complete history.
						unverified = true;
						break;
					}
				}
			}
			m_pending.swap(next);
			m_unverified = unverified;
		}
	};
}
