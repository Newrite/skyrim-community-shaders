#pragma once

#include <cstdint>

namespace RE { class BSRenderPass; }
struct ID3D11Query;

namespace LabIndirect
{
	// Set only on the immediate thread inside the primary opaque scope.
	inline thread_local bool preSubmitActive{};
	inline thread_local ID3D11Query* closingQuery{};

	inline bool IsObjectTechnique(uint32_t technique) noexcept
	{
		return technique == 0x5510002D || technique == 0x5510002E || technique == 0x5510802E;
	}

	bool ObserveDraws() noexcept;
	bool BeforeSetup(RE::BSRenderPass* pass, uint32_t technique) noexcept;
	void AfterSetup() noexcept;
}
