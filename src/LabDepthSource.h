#pragma once

#include "LabDepthPolicy.h"

#include <d3d11.h>
#include <wrl/client.h>

namespace LabDepth
{
	// Render-thread only. The copy is produced by the engine before opaque.
	// Clear at the end of the consumer window, since the engine later overwrites it.
	class PrepassSource
	{
	public:
		bool Publish(LabDepthPolicy::ViewStamp stamp, ID3D11ShaderResourceView* originalCopy,
			ID3D11DepthStencilView* liveMain, bool worldView);
		ID3D11ShaderResourceView* Acquire(LabDepthPolicy::ViewStamp stamp, bool beforeOpaque, bool worldView) const noexcept;
		void Clear() noexcept;

	private:
		LabDepthPolicy::ViewStamp published{};
		Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> source;
	};
}
