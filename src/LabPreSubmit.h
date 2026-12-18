#pragma once

#include <cstdint>

namespace RE { class BSRenderPass; }

namespace LabIndirect
{
	// Set only on the immediate thread inside the primary opaque scope.
	inline thread_local bool preSubmitActive{};

	bool ObserveDraws() noexcept;
	bool BeforeSetup(RE::BSRenderPass* pass, uint32_t technique) noexcept;
	void AfterSetup() noexcept;
}
