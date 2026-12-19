#pragma once

#include <atomic>
#include <cstdint>

namespace LabPresentHealth
{
	inline std::atomic<uint64_t> succeeded{};
	inline std::atomic<uint32_t> firstFailure{};
	inline std::atomic<uint32_t> removalReason{};
}
