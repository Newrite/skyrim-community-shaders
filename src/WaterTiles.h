#pragma once

#include "Features/UnifiedWater/WaterCache.h"
#include <nlohmann/json_fwd.hpp>

namespace OfflineBatches
{
	using WaterRow = std::pair<RE::BSTriShape*, const WaterCache::Instruction*>;
	void LoadWaterTiles();
	bool CompareWaterTiles();
	void AppendWaterTiles(RE::BSMultiBoundNode* water, RE::TESWorldSpace* world, int level, int x, int y, std::vector<WaterRow>& built);
	void ForgetWaterTiles(RE::BSMultiBoundNode* water);
	nlohmann::json WaterControl(const nlohmann::json& args);
}
