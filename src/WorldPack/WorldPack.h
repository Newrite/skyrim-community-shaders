#pragma once

#include <cstddef>
#include <nlohmann/json_fwd.hpp>

namespace WorldPack
{
	/** @brief Reserve the five independent SE callsite stubs only for an explicitly marked run. */
	[[nodiscard]] std::size_t Reserve();

	/** @brief Install after the Lighting setup hooks, before render work begins. */
	void Install();

	/** @brief Publish the presenting thread's last frame and admit the next gameplay frame. */
	void Frame(bool gameplay, bool healthy);

	/** @brief Control a bounded stock, reference or packing experiment. */
	nlohmann::json Control(const nlohmann::json& args);
}
