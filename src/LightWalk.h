#pragma once

#include <nlohmann/json_fwd.hpp>

namespace LabPlayerLinks
{
	bool WalkEligible() noexcept;
}

namespace LightWalk
{
	bool Install();
	void Frame(bool allow);
	nlohmann::json Control(const nlohmann::json& args);
}
