#pragma once

#include <atomic>
#include <nlohmann/json_fwd.hpp>

namespace DrawSurvey
{
	inline std::atomic<bool> detailed{};
	bool EnabledAtStartup();
	void Install(ID3D11DeviceContext* ctx);
	bool InstallIndexed(ID3D11DeviceContext* ctx);
	bool Busy() noexcept;
	void EndFrame();
	void BeginFrame();
	void Tag(RE::BSRenderPass* pass);
	void BeginUtilityTag(const RE::BSRenderPass* pass);
	void EndUtilityTag(const RE::BSRenderPass* pass);
	void Grass(ID3D11Buffer* args, uint32_t offset, uint32_t tier, const char* texture);
	void EndGrass();
	nlohmann::json Control(const nlohmann::json& args);
}
