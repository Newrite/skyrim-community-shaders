#pragma once

#include <charconv>
#include <cstdint>
#include <string_view>

namespace WaterPackets
{
	// Require bit equality unless both pixel programs prove the component
	// unread. A relative index, unknown syntax or missing operand list leaves
	// the original 224-byte check intact. Run only on permutation creation.
	inline constexpr uint64_t AllMaterialWords = (uint64_t{ 1 } << 56) - 1;
	inline uint64_t PixelMaterialReads(std::string_view text)
	{
		auto nextLine = [&]() {
			const auto end = text.find('\n');
			const auto line = text.substr(0, end);
			text.remove_prefix(end == text.npos ? text.size() : end + 1);
			return line;
		};
		uint64_t words{};
		uint32_t registers{};
		bool pixel{};
		while (!text.empty()) {
			auto line = nextLine();
			if (line.starts_with("//"))
				continue;
			if (line.starts_with("ps_5_0"))
				pixel = true;
			constexpr std::string_view declaration{ "dcl_constantbuffer CB1[" };
			if (line.starts_with(declaration)) {
				const char* last = line.data() + line.size();
				const auto [ptr, ec] = std::from_chars(line.data() + declaration.size(), last, registers);
				if (ec != std::errc{} || registers > 14 ||
					!std::string_view(ptr, last).starts_with("], immediateIndexed"))
					return AllMaterialWords;
				continue;
			}
			if (line.find("CB1[") != line.npos)
				return AllMaterialWords;
			for (auto start = line.find("cb1["); start != line.npos; start = line.find("cb1[")) {
				line.remove_prefix(start + 4);
				uint32_t index{};
				const char* last = line.data() + line.size();
				const auto [ptr, ec] = std::from_chars(line.data(), last, index);
				if (ec != std::errc{} || index >= registers)
					return AllMaterialWords;
				line = std::string_view(ptr, last);
				if (!line.starts_with("]."))
					return AllMaterialWords;
				line.remove_prefix(2);
				const auto width = line.find_first_not_of("xyzw");
				const size_t n = width == line.npos ? line.size() : width;
				if (n < 1 || n > 4)
					return AllMaterialWords;
				for (size_t j = 0; j < n; ++j) {
					const auto component = std::string_view("xyzw").find(line[j]);
					words |= uint64_t{ 1 } << (index * 4 + component);
				}
				line.remove_prefix(n);
				if (!line.empty() && std::string_view(", \r\t|)").find(line.front()) == line.npos)
					return AllMaterialWords;
			}
		}
		return pixel && registers && words ? words : AllMaterialWords;
	}
}
