#pragma once

#include <cstdint>
#include <utility>

namespace FramePipeline::Lighting::MaterialProbe
{
	inline constexpr std::uint32_t kMaxPixelBytes = 288;

	struct Writer
	{
		const void* context{};
		const void* resource{};
		const void* shader{};
		const void* mapped{};
		std::uint32_t bytes{};

		[[nodiscard]] explicit operator bool() const noexcept
		{
			return context && resource && shader && mapped && bytes && bytes <= kMaxPixelBytes && !(bytes & 15u);
		}
	};

	/// Per-world native writer evidence. The mapped address is used only for comparison.
	class Sequence
	{
	public:
		void Map(const void* resource, Writer writer) noexcept
		{
			if (pending.resource == resource)
				pending = {};
			if (paired.resource == resource)
				paired = {};
			if (writer && writer.resource == resource)
				pending = writer;
		}

		[[nodiscard]] bool Unmap(const void* context, const void* resource, const void* shader,
			const void* cpuGroup, unsigned subresource) noexcept
		{
			if (!pending || pending.resource != resource) {
				if (paired.resource == resource)
					paired = {};
				return false;
			}
			const auto seen = std::exchange(pending, {});
			if (subresource || seen.context != context || seen.shader != shader || seen.mapped != cpuGroup)
				return false;
			paired = seen;
			return true;
		}

		[[nodiscard]] bool Matches(const void* context, const void* resource, const void* shader,
			std::uint32_t bytes) const noexcept
		{
			return paired && paired.context == context && paired.resource == resource &&
			       paired.shader == shader && paired.bytes == bytes;
		}

	private:
		Writer pending, paired;
	};
}
