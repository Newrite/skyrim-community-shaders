#pragma once

#include <atomic>
#include <nlohmann/json_fwd.hpp>

namespace LabPlayerLinks
{
	// Experimental, scoped to one player 3D walk on SE 1.5.97.
	extern std::atomic<bool> active;
	void Install();
	bool Handled(RE::BSShaderProperty*, RE::BSLight*) noexcept;
	nlohmann::json Control(const nlohmann::json&);
}
