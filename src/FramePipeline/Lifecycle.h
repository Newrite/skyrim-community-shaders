#pragma once

#include <cstddef>
#include <cstdint>

namespace FramePipeline::Lifecycle
{
	using Callback = void (*)() noexcept;

	enum class State : std::uint8_t
	{
		Disabled,
		UnsupportedRuntime,
		UnexpectedCode,
		TrampolineFull,
		Installed,
		OwnerUnclaimed,
		OwnerMismatch,
		Called
	};

	/** Reserve main-loop callback trampoline capacity before SKSE allocation. */
	[[nodiscard]] std::size_t Reserve() noexcept;

	/** Wrap the native main loop once, then join workers on its return before downstream shutdown handlers. */
	[[nodiscard]] bool Install(Callback callback);

	/** Record the verified render owner immediately before starting its publication worker. */
	[[nodiscard]] bool ClaimOwner() noexcept;

	/** Read installation state or the last shutdown disposition. */
	[[nodiscard]] State Status() noexcept;
}
