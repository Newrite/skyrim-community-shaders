#pragma once
#include <nlohmann/json_fwd.hpp>
namespace LodBatches
{
	void DataLoaded();
	void QueueUpdate();
	void Reset();
	nlohmann::json Control(const nlohmann::json& args);
}
