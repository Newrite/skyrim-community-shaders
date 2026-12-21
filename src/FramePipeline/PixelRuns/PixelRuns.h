#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <nlohmann/json_fwd.hpp>

namespace PixelRuns
{
	namespace Detail
	{
		inline constinit std::atomic_bool installed{};
	}

	[[nodiscard]] inline bool Enabled() noexcept
	{
		return Detail::installed.load(std::memory_order_acquire);
	}

	[[nodiscard]] std::size_t Reserve();
	void Install();
	void Frame(bool gameplay, bool healthy);
	nlohmann::json Control(const nlohmann::json& args);

	/** @brief Enter only around the original graphics-state commit, before later CS resource pushes. */
	[[nodiscard]] bool Enter(bool compute, const void* returnPC) noexcept;
	void Leave() noexcept;
}
