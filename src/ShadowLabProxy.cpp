#include "ShadowLabProxy.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <utility>

namespace ShadowLab::Proxy
{
	bool MatchesBytes(const Rule& rule, std::span<const uint8_t> vb, std::span<const uint8_t> ib)
	{
		return std::ranges::equal(rule.vertexBytes, vb) && std::ranges::equal(rule.indexBytes, ib);
	}

	bool Load(std::string_view leaf, Rule& rule, std::string& error)
	{
		if (leaf.size() > 96 || !leaf.ends_with(".shadowidx") || leaf.starts_with('.') ||
			leaf.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.") != std::string_view::npos ||
			leaf.find("..") != std::string_view::npos) {
			error = "expected a local .shadowidx basename";
			return false;
		}
		const auto directory = std::filesystem::path("Data/SKSE/Plugins/CommunityShaders/ShadowLab");
		std::ifstream stream(directory / std::string(leaf), std::ios::binary);
		constexpr uint32_t maxBytes = 2 * 1024 * 1024;
		// Native SE and the offline packer both encode little-endian uint32/u16.
		std::array<char, 8> version{};
		std::array<uint32_t, 9> fields{};
		stream.read(version.data(), version.size());
		stream.read(reinterpret_cast<char*>(fields.data()), sizeof(fields));
		const auto [ref, base, stride, count, vb, ib, reduced, modelSize, shapeSize] = fields;
		if (!stream || std::string_view(version.data(), version.size()) != "CSIDX001" || !ref || !base ||
			(stride != 28 && stride != 32) || count > maxBytes / 2 || !count || count % 3 ||
			!vb || vb > maxBytes || vb % stride || ib != 2 * count ||
			!reduced || reduced >= count || reduced % 3 || !modelSize || modelSize > 260 || !shapeSize || shapeSize > 128) {
			error = "invalid proxy header";
			return false;
		}
		Rule candidate;
		candidate.ref = ref;
		candidate.base = base;
		candidate.stride = stride;
		candidate.originalCount = count;
		candidate.model.resize(modelSize);
		candidate.leaf.resize(shapeSize);
		candidate.vertexBytes.resize(vb);
		candidate.indexBytes.resize(ib);
		candidate.replacement.resize(reduced);
		stream.read(candidate.model.data(), modelSize);
		stream.read(candidate.leaf.data(), shapeSize);
		stream.read(reinterpret_cast<char*>(candidate.vertexBytes.data()), vb);
		stream.read(reinterpret_cast<char*>(candidate.indexBytes.data()), ib);
		stream.read(reinterpret_cast<char*>(candidate.replacement.data()), 2 * reduced);
		if (!stream || stream.peek() != EOF ||
			std::ranges::any_of(candidate.replacement, [limit = vb / stride](uint16_t i) { return i >= limit; })) {
			error = "invalid proxy payload";
			return false;
		}
		rule = std::move(candidate);
		return true;
	}
}
