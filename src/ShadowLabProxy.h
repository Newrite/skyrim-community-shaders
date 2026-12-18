#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ShadowLab::Proxy
{
	struct Rule
	{
		uint32_t ref{}, base{}, stride{}, originalCount{};
		std::string model, leaf;
		std::vector<uint8_t> vertexBytes, indexBytes;
		std::vector<uint16_t> replacement;
	};

	bool MatchesBytes(const Rule& rule, std::span<const uint8_t> vb, std::span<const uint8_t> ib);
	bool Load(std::string_view leaf, Rule& rule, std::string& error);
}
