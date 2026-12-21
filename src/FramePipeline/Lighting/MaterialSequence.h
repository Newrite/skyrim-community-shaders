#pragma once

#include <cstdint>
#include <limits>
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

	// A writer is published only after the actual Unmap returns. A later observed
	// Map or unmatched Unmap of the same resource invalidates the relevant state.
	class ExactSequence
	{
	public:
		void Map(const void* resource, Writer writer, const void* stack) noexcept
		{
			Invalidate(resource);
			if (writer && writer.resource == resource && stack)
				pending = { writer, stack };
		}

		[[nodiscard]] std::uint64_t Begin(const void* context, const void* resource, const void* shader,
			const void* cpuGroup, unsigned subresource, const void* nativeStack) noexcept
		{
			if (paired.resource == resource)
				paired = {};
			if (closing.resource == resource) {
				closing = {};
				closeSerial = 0;
			}
			if (pending.writer.resource != resource)
				return 0;
			const auto sampled = std::exchange(pending, {});
			if (!sampled.writer || !nativeStack || sampled.stack != nativeStack || subresource ||
			    sampled.writer.context != context || sampled.writer.shader != shader ||
			    sampled.writer.mapped != cpuGroup || closeSerial ||
			    next == (std::numeric_limits<std::uint64_t>::max)())
				return 0;
			closing = sampled.writer;
			return closeSerial = ++next;
		}

		[[nodiscard]] bool Finish(std::uint64_t serial) noexcept
		{
			if (!serial || serial != closeSerial || !closing)
				return false;
			paired = std::exchange(closing, {});
			closeSerial = 0;
			return true;
		}

		[[nodiscard]] bool Pending(const void* resource) const noexcept
		{
			return pending.writer && pending.writer.resource == resource;
		}

		[[nodiscard]] bool Matches(const void* context, const void* resource, const void* shader,
			std::uint32_t bytes) const noexcept
		{
			return paired && paired.context == context && paired.resource == resource &&
			       paired.shader == shader && paired.bytes == bytes;
		}

	private:
		struct Mapping { Writer writer; const void* stack{}; };

		void Invalidate(const void* resource) noexcept
		{
			if (pending.writer.resource == resource)
				pending = {};
			if (paired.resource == resource)
				paired = {};
			if (closing.resource == resource) {
				closing = {};
				closeSerial = 0;
			}
		}

		Mapping pending;
		Writer closing, paired;
		std::uint64_t next{}, closeSerial{};
	};
}
