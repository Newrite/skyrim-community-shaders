#pragma once

#include <cstddef>
#include <cstdint>

namespace RE
{
	class BSDynamicTriShape;
}

namespace FramePipeline::Jobs::Morph
{
	/** @brief Certify concurrent readers and writers honor this lock or cannot overlap this shape. */
	using ReaderAuthority = bool (*)(const RE::BSDynamicTriShape*) noexcept;

	struct Status
	{
		const char* state{};
		std::uint32_t remaining{}, allocated{}, qualified{}, applied{}, readerUnavailable{};
		std::uint32_t scratch{}, extent{}, stride{}, destination{}, alias{}, lock{}, owner{};
	};

	[[nodiscard]] bool Requested() noexcept;
	[[nodiscard]] std::size_t Reserve() noexcept;
	[[nodiscard]] bool Install(ReaderAuthority = nullptr) noexcept;
	[[nodiscard]] Status GetStatus() noexcept;
}
