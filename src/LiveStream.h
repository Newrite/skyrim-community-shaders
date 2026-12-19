#pragma once

#include <cstdint>
#include <nlohmann/json_fwd.hpp>

struct ID3D11DeviceContext;
namespace RE { class BSRenderPass; }

namespace LiveStream
{
	using IndexedCall = void (*)(ID3D11DeviceContext*, uint32_t, uint32_t, int32_t);
	void InstallLayoutWitness(ID3D11DeviceContext*);
	bool Busy() noexcept;
	bool Enabled() noexcept;
	void BeginFrame(ID3D11DeviceContext*) noexcept;
	void EndFrame(ID3D11DeviceContext*) noexcept;
	void Flush(ID3D11DeviceContext*) noexcept;
	bool TryIndexed(ID3D11DeviceContext*, const RE::BSRenderPass*, uint32_t count,
		uint32_t first, int32_t base, IndexedCall) noexcept;
	nlohmann::json Control(const nlohmann::json&);
}
