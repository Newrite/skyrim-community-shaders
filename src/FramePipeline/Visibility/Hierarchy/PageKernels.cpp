#include "PageKernels.h"

#include "Bytecode.h"
#include "Utils/D3D.h"

namespace FramePipeline::Visibility::Hierarchy
{
	bool Programs::Initialize(ID3D11Device* device) noexcept
	{
		if (!device || uniform_)
			return false;
		Programs next;
		const auto create = [&](auto& target, const auto& code, const char* name) {
			if (FAILED(device->CreateComputeShader(code, sizeof(code), nullptr, target.GetAddressOf())) || !target)
				return false;
			Util::SetResourceName(target.Get(), "FramePipeline::%s", name);
			return true;
		};
		if (!create(next.uniform_, Bytecode::Uniform, "Packet roots uniform") ||
			!create(next.laneZero_, Bytecode::LaneZero, "Packet roots lane zero") ||
			!create(next.rootsOnly_, Bytecode::RootsOnly, "Packet roots only"))
			return false;
		*this = std::move(next);
		return true;
	}

	ID3D11ComputeShader* Programs::Selector(Mode mode) const noexcept
	{
		switch (mode) {
		case Mode::Uniform: return uniform_.Get();
		case Mode::LaneZero: return laneZero_.Get();
		case Mode::RootsOnly: return rootsOnly_.Get();
		case Mode::Off: return nullptr;
		}
		return nullptr;
	}
}
