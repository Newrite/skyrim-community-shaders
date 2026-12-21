#pragma once

#include <atomic>
#include <cstdint>
#include <nlohmann/json_fwd.hpp>

namespace FramePipeline::NativeCommit
{
	// A zero serial leaves the existing CS detour on its original path.
	inline constinit std::atomic_uint64_t active{};
	inline constinit std::atomic_bool installed{};

	void BeforeAttach(std::uintptr_t entry) noexcept;
	void AfterAttach(std::uintptr_t predecessor, std::uintptr_t thunk) noexcept;
	void Frame(bool gameplay, bool healthy);
	nlohmann::json Control(const nlohmann::json& args);
	[[nodiscard]] bool Omit(std::uint64_t serial, const void* caller, std::uintptr_t predecessor, bool& verify) noexcept;
	void CheckForward(std::uint64_t serial) noexcept;
}
