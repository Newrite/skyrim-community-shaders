#pragma once

#include <cstdint>
#include <nlohmann/json_fwd.hpp>

struct ID3D11DeviceContext;
struct ID3D11PixelShader;
struct ID3D10Blob;
struct ID3D11DeviceChild;

namespace RE
{
	class BSRenderPass;
}

namespace WaterBatch
{
	struct Consumed
	{
		uint32_t i{}, count{}, flags{}, technique{}, frame{};
	};
	// Cheap gates for the two high-frequency hooks. Do not lose the
	// expected next pass or allow a nested non-water draw to reuse a scope.
	inline thread_local Consumed consumed{};
	inline thread_local bool auditDraws{};
	using IndexedCall = void (*)(ID3D11DeviceContext*, uint32_t, uint32_t, int32_t);
	void RecordPixelReads(ID3D11PixelShader*, ID3D10Blob*);
	bool Busy() noexcept;
	bool Active() noexcept;
	bool UtilityDisjoint(ID3D11DeviceContext*) noexcept;
	bool ConsumedPass(RE::BSRenderPass*, uint32_t, bool, uint32_t);
	void BeginFrame(ID3D11DeviceContext*);
	void EndFrame(ID3D11DeviceContext*);
	bool Indexed(ID3D11DeviceContext*, uint32_t count, uint32_t first, int32_t base, IndexedCall);
	void Flush(ID3D11DeviceContext*);
	void Query(ID3D11DeviceContext*, bool begin);
	nlohmann::json Control(const nlohmann::json&);
}
