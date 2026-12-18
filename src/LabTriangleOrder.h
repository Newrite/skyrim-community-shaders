#pragma once

#include <d3d11.h>
#include <nlohmann/json.hpp>

namespace LabTriangleOrder
{
	bool Install();
	nlohmann::json Report();

	// Device-private metadata retained for the offline survey, never a second buffer.
	inline constexpr GUID key{ 0xa584bacc, 0x7d34, 0x4c6a, { 0x8e, 0xa4, 0xab, 0x83, 0x35, 0x37, 0xf0, 0x79 } };
	struct Marker
	{
		uint32_t slot, triangles, applied;
	};

	inline void Tag(ID3D11Buffer* ib, nlohmann::json& row)
	{
		Marker m{};
		UINT size = sizeof(m);
		if (ib && SUCCEEDED(ib->GetPrivateData(key, &size, &m)) && size == sizeof(m) && m.slot)
			row["triangleOrder"] = { { "slot", m.slot }, { "triangles", m.triangles }, { "applied", m.applied } };
	}
}
