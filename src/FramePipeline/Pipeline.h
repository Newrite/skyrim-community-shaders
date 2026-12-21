#pragma once

#include <cstddef>
#include <cstdint>
#include <d3d11.h>
#include <nlohmann/json_fwd.hpp>

namespace UtilityWorldCapture
{
	struct Pending;
}

namespace FramePipeline
{
	using OriginalDraw = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, INT);

	/** @brief SE-only startup, menu and frame hooks. Disabled unless explicitly requested. */
	[[nodiscard]] bool Requested() noexcept;
	[[nodiscard]] std::size_t Reserve() noexcept;
	void BeforeDevice();
	void DataLoaded();
	void InvalidateScene() noexcept;
	void Frame(bool gameplay, bool healthy) noexcept;
	[[nodiscard]] bool CaptureDepth() noexcept;
	void BeginDepth(std::uint64_t epoch) noexcept;
	void EndDepth(std::uint64_t epoch) noexcept;

	/** @brief True only after the actual game command or loss of safe native state. */
	[[nodiscard]] bool Indexed(const UtilityWorldCapture::Pending* capture, ID3D11DeviceContext* context,
		OriginalDraw original, bool exclusive) noexcept;
	[[nodiscard]] nlohmann::json Control(const nlohmann::json& args);
}
