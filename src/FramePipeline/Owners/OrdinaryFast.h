#pragma once

#include <cstddef>

namespace FramePipeline::Owners::OrdinaryFast
{
	/** @brief Reserve both independently requested startup experiments. */
	[[nodiscard]] std::size_t Reserve() noexcept;
	/** @brief Install only over the pinned SE caller and native descendants. */
	void Install();
	/** @brief Check the ordinary dispatcher and exact live stock or owned edges. */
	[[nodiscard]] bool Intact() noexcept;
}
