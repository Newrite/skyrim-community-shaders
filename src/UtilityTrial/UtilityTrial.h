#pragma once

#include <cstdint>
#include <d3d11_3.h>
#include <nlohmann/json_fwd.hpp>

namespace UtilityTrial
{
	using Native = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, INT);
	/** @brief True for an issued pilot draw or a terminal failure with untrusted live state. */
	[[nodiscard]] bool Indexed(ID3D11DeviceContext* context, const void* returnPC, UINT count,
		UINT first, INT base, Native original, bool exclusive, std::uint32_t& suffix) noexcept;
	[[nodiscard]] bool CaptureDepth() noexcept;
	/** @brief Complete the old frame before admitting work for the next one. */
	void Frame(bool gameplay, bool healthy);
	/** @brief Queue a finite trial or read the last main-thread publication. */
	nlohmann::json Control(const nlohmann::json& args);
}
