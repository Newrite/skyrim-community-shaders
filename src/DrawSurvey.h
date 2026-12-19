#pragma once

#include <atomic>
#include <nlohmann/json_fwd.hpp>

namespace DrawSurvey
{
	inline std::atomic<bool> detailed{};
	inline thread_local bool lightingTrial{};
	bool EnabledAtStartup();
	bool Installed() noexcept;
	bool WaterInstalled() noexcept;
	void Install(ID3D11DeviceContext* ctx);
	bool InstallIndexed(ID3D11DeviceContext* ctx);
	bool Busy() noexcept;
	void EndFrame();
	void BeginFrame();
	void Tag(RE::BSRenderPass* pass);
	void AfterLighting(const RE::BSRenderPass* pass, uint32_t renderFlags) noexcept;
	void BeginUtilityTag(const RE::BSRenderPass* pass);
	void EndUtilityTag(const RE::BSRenderPass* pass);
	void Grass(ID3D11Buffer* args, uint32_t offset, uint32_t tier, const char* texture);
	void EndGrass();
	nlohmann::json Control(const nlohmann::json& args);
}
