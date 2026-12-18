#pragma once
#include <nlohmann/json_fwd.hpp>
namespace LodBatches
{
	void DataLoaded();
	void QueueUpdate();
	void Reset();
	// Modes 6 and 7 use v2 live segment proofs for primary geometry lists.
	// Mode 6 observes the original list. Mode 7 may substitute proven packets.
	nlohmann::json Control(const nlohmann::json& args);
}
