#pragma once

#include <cstdint>
#include <nlohmann/json_fwd.hpp>

struct ID3D11DeviceContext;
struct ID3D11DeviceChild;

namespace WaterBatch
{
	using IndexedCall = void (*)(ID3D11DeviceContext*, uint32_t, uint32_t, int32_t);
	bool Busy() noexcept;
	bool Active() noexcept;
	void BeginFrame(ID3D11DeviceContext*);
	void EndFrame(ID3D11DeviceContext*);
	bool Indexed(ID3D11DeviceContext*, uint32_t count, uint32_t first, int32_t base, IndexedCall);
	void Flush(ID3D11DeviceContext*);
	void Query(ID3D11DeviceContext*, bool begin);
	nlohmann::json Control(const nlohmann::json&);
}
