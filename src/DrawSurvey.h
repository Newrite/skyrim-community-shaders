#pragma once

#include "FramePipeline/Transport/StackObserver.h"

#include <atomic>
#include <nlohmann/json_fwd.hpp>

namespace DrawSurvey
{
	inline std::atomic<bool> detailed{};
	inline thread_local bool lightingTrial{};
	bool EnabledAtStartup();
	bool Installed() noexcept;
	bool ReceiverIndexedCurrent(ID3D11DeviceContext* ctx) noexcept;
	bool WaterInstalled() noexcept;
	FramePipeline::Transport::StackObserver::Profile StackProfile() noexcept;
	void ObserveStack(FramePipeline::Transport::StackObserver::Stage stage, ID3D11DeviceContext* context,
		std::int32_t providerResult = FramePipeline::Transport::StackObserver::kUnknownResult) noexcept;
	void Install(ID3D11DeviceContext* ctx);
	bool InstallIndexed(ID3D11DeviceContext* ctx, bool utilityOnly = false, bool bridgeWater = false);
	bool Busy() noexcept;
	void EndFrame();
	void BeginFrame();
	void Tag(RE::BSRenderPass* pass);
	void AfterLighting(const RE::BSRenderPass* pass, uint32_t renderFlags) noexcept;
	void BeginUtilityTag(const RE::BSRenderPass* pass);
	void EndUtilityTag(const RE::BSRenderPass* pass);
	void Grass(ID3D11Buffer* args, uint32_t offset, uint32_t tier, const char* texture, int inputMode, uint64_t lease);
	void GrassRoute(bool ordered, bool scratch);
	void EndGrassDraw();
	void EndGrass();
	nlohmann::json Control(const nlohmann::json& args);
}
