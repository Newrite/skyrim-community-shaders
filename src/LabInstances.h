#pragma once

#include <cstdint>
#include <nlohmann/json_fwd.hpp>

struct ID3D11DeviceContext;
namespace RE
{
	class BSRenderPass;
}

namespace LabInstances
{
	// All functions except Busy and Control are called on the immediate
	// render thread. A stopped capture adds no graphics API calls.
	bool Busy() noexcept;
	void BeginFrame(ID3D11DeviceContext* ctx) noexcept;
	void EndFrame() noexcept;
	void Tag(const RE::BSRenderPass* pass, uint32_t renderFlags) noexcept;
	void ObserveIndexed(ID3D11DeviceContext* ctx, uint32_t indexCount, uint32_t firstIndex, int32_t baseVertex) noexcept;
	void Barrier(ID3D11DeviceContext* ctx) noexcept;
	nlohmann::json Control(const nlohmann::json& args);
}
