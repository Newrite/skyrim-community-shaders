#pragma once

#include "LabDepthPolicy.h"

#include <d3d11.h>

namespace LabDepth
{
	// A single finite, explicitly armed window on the immediate render thread.
	// The caller must pass the canonical world-view stamp before each depth scope.
	class EmptyScissorTrial
	{
	public:
		struct Totals
		{
			uint32_t observedFrames{};
			uint32_t inspected{};
			uint32_t certified{};
			uint32_t omitted{};
		};

		bool Arm(LabDepthPolicy::TrialMode mode, uint32_t frames, uint32_t stride, uint32_t budget);
		void AdvancePresent() noexcept;
		void BeginDepth(ID3D11DeviceContext* immediate, ID3D11DepthStencilView* mainDepth,
			LabDepthPolicy::ViewStamp current, bool canonicalWorld, bool cutOrReset);
		bool OmitDraw(ID3D11DeviceContext* immediate);
		void EndDepth() noexcept;
		void Cancel() noexcept;
		const Totals& Read() const noexcept { return totals; }

	private:
		LabDepthPolicy::TrialMode mode{ LabDepthPolicy::TrialMode::Disabled };
		LabDepthPolicy::ViewStamp first{};
		LabDepthPolicy::ViewStamp view{};
		ID3D11DeviceContext* context{};
		ID3D11DepthStencilView* dsv{};
		uint32_t window{};
		uint32_t elapsed{};
		uint32_t stride{};
		uint32_t budget{};
		uint32_t uavCount{};
		uint32_t ordinal{};
		uint32_t inspected{};
		Totals totals{};
	};
}
