#pragma once

#include <d3d11.h>
#include <nlohmann/json.hpp>
#include <string_view>

struct GrassCullBuffers;

// Optional DevBench experiment. Never changes the color instance list.
namespace GrassDepthOrder
{
	nlohmann::json Control(const nlohmann::json& args, std::string_view command, bool loaded);
	void Clear();
	void Dispatch(ID3D11DeviceContext* ctx, const GrassCullBuffers& current, uint32_t buckets, uint32_t maxGroups);
	bool Draw(ID3D11DeviceContext* ctx, const GrassCullBuffers& current, uint32_t tier, ID3D11Buffer* args, uint32_t offset);
}
