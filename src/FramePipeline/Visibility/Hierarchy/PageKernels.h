#pragma once

#include "Mode.h"
#include "PacketRoots.h"

#include <d3d11.h>
#include <wrl/client.h>

namespace FramePipeline::Visibility::Hierarchy
{
	class Programs
	{
	public:
		[[nodiscard]] bool Initialize(ID3D11Device*) noexcept;
		[[nodiscard]] ID3D11ComputeShader* Selector(Mode) const noexcept;

	private:
		Microsoft::WRL::ComPtr<ID3D11ComputeShader> uniform_, laneZero_, rootsOnly_;
	};

	struct PageOption
	{
		const Programs* programs{};
		Mode mode{};
	};

	struct Selection
	{
		Mode mode{};
		RootStats occupancy{};
	};
}
