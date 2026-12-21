#pragma once

#include <cstdint>
#include <span>
#include <string_view>

namespace FramePipeline::Sources::Layout
{
	enum class Verdict : std::uint32_t { unsupported = 1, positionFloat4 = 2, conflict = 3 };

	struct Element
	{
		std::string_view semantic{};
		std::uint32_t index{}, format{}, slot{}, offset{}, classification{}, stepRate{};
	};

	constexpr bool Position(std::string_view name) noexcept
	{
		constexpr std::string_view expected = "POSITION";
		if (name.size() != expected.size())
			return false;
		for (std::size_t i = 0; i != name.size(); ++i) {
			const char value = name[i] >= 'a' && name[i] <= 'z' ? static_cast<char>(name[i] - 'a' + 'A') : name[i];
			if (value != expected[i])
				return false;
		}
		return true;
	}

	constexpr Verdict Classify(std::span<const Element> elements) noexcept
	{
		bool found{};
		for (const auto& element : elements) {
			if (element.index || !Position(element.semantic))
				continue;
			if (found || element.format != 2 || element.slot || element.offset ||
				element.classification || element.stepRate)
				return Verdict::unsupported;
			found = true;
		}
		return found ? Verdict::positionFloat4 : Verdict::unsupported;
	}

	constexpr Verdict Merge(Verdict previous, Verdict observed) noexcept
	{
		return previous == observed ? previous : Verdict::conflict;
	}
}
