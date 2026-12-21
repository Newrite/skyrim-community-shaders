#pragma once

#include "Sample.h"

#include <nlohmann/json_fwd.hpp>

namespace FramePipeline::Motion
{
	// Call on the verified primary game thread. No pose reads are needed when inactive.
	[[nodiscard]] bool Active() noexcept;
	[[nodiscard]] Sample ReadSample(Serial qpc, Serial frame, Serial scene, bool gameplay) noexcept;
	void Frame(const Sample&, Serial trialId = 0, const Counts* cumulative = nullptr) noexcept;

	nlohmann::json Control(const nlohmann::json&);
}
