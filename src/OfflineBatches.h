#pragma once

#include <atomic>
#include <nlohmann/json_fwd.hpp>

namespace OfflineBatches
{
	void DataLoaded();
	void QueueUpdate();
	void Reset();
	nlohmann::json Control(const nlohmann::json& args);

	inline std::atomic<bool> diagnostics{};
	void CountLightingPass(RE::BSGeometry* geometry);
}
