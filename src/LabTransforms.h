#pragma once

#include <nlohmann/json_fwd.hpp>

namespace LabTransforms
{
	// Install once at kPostPostLoad. Only the startup marker enables the SE call-site hooks.
	void Install();
	// Both frame boundaries run on the native Present thread.
	void BeginFrame(bool allow);
	void EndFrame();
	[[nodiscard]] bool Busy() noexcept;
	nlohmann::json Control(const nlohmann::json& args);
}
