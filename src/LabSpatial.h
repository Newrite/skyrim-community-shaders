#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <numeric>
#include <span>
#include <utility>
#include <vector>

// Portable BVH builder for the replay and its CPU structure tests. Each root
// owns a contiguous range in the visibility buffer. Nodes are in preorder,
// so a compute lane can reject an entire subtree without a stack or atomics.
namespace LabSpatial
{
	struct Box
	{
		std::array<float, 3> lower, upper;
	};

	struct Node
	{
		std::array<float, 3> lower{};
		uint32_t begin{};
		std::array<float, 3> upper{};
		uint32_t end{};
		uint32_t next{}, internal{}, padding[2]{};
	};
	static_assert(sizeof(Node) == 48);

	struct Tree
	{
		std::vector<Node> nodes;
		std::vector<uint32_t> slots;  // original instance -> visibility slot
		uint32_t roots{};
	};

	inline Tree Build(std::span<const Box> boxes)
	{
		Tree result;
		if (boxes.empty() || boxes.size() > 100000)
			return result;
		using Ids = std::vector<uint32_t>;
		std::map<std::pair<int, int>, Ids> cells;
		const auto center = [&](uint32_t id, size_t k) {
			return (boxes[id].lower[k] + boxes[id].upper[k]) * 0.5f;
		};
		for (uint32_t i = 0; i < boxes.size(); ++i) {
			for (size_t k = 0; k < 3; ++k)
				if (!(boxes[i].lower[k] >= -1.e9f && boxes[i].upper[k] <= 1.e9f &&
					boxes[i].lower[k] <= boxes[i].upper[k]))
					return {};
			cells[{ static_cast<int>(std::floor(center(i, 0) / 32768.f)),
				static_cast<int>(std::floor(center(i, 1) / 32768.f)) }].push_back(i);
		}
		auto split = [&](std::span<uint32_t> ids) {
			size_t axis = 0;
			float best = -1;
			for (size_t k = 0; k < 3; ++k) {
				float low = center(ids[0], k), high = low;
				for (const auto id : ids) {
					low = (std::min)(low, center(id, k));
					high = (std::max)(high, center(id, k));
				}
				if (high - low > best) {
					best = high - low;
					axis = k;
				}
			}
			std::stable_sort(ids.begin(), ids.end(), [&](uint32_t a, uint32_t b) {
				return center(a, axis) < center(b, axis);
			});
			return (ids.size() + 1) / 2;
		};
		std::vector<std::span<uint32_t>> regions;
		const auto partition = [&](auto&& recurse, std::span<uint32_t> ids) -> void {
			if (ids.size() > 64) {
				const auto half = split(ids);
				recurse(recurse, ids.first(half));
				recurse(recurse, ids.subspan(half));
			} else {
				regions.push_back(ids);
			}
		};
		for (auto& pair : cells)
			partition(partition, pair.second);

		result.roots = static_cast<uint32_t>(regions.size());
		result.nodes.resize(result.roots);  // start/end of each tree
		result.slots.resize(boxes.size());
		uint32_t cursor = 0;
		const auto emit = [&](auto&& recurse, std::span<uint32_t> ids) -> void {
			const auto at = result.nodes.size();
			Node node{};
			node.lower = boxes[ids[0]].lower;
			node.upper = boxes[ids[0]].upper;
			for (const auto id : ids)
				for (size_t k = 0; k < 3; ++k) {
					node.lower[k] = (std::min)(node.lower[k], boxes[id].lower[k]);
					node.upper[k] = (std::max)(node.upper[k], boxes[id].upper[k]);
				}
			node.begin = cursor;
			result.nodes.emplace_back();
			if (ids.size() > 8) {
				node.internal = 1;
				const auto half = split(ids);
				recurse(recurse, ids.first(half));
				recurse(recurse, ids.subspan(half));
			} else {
				for (auto id : ids)
					result.slots[id] = cursor++;
			}
			node.end = cursor;
			node.next = static_cast<uint32_t>(result.nodes.size());
			result.nodes[at] = node;
		};
		for (uint32_t i = 0; i < result.roots; ++i) {
			const auto start = static_cast<uint32_t>(result.nodes.size());
			emit(emit, regions[i]);
			result.nodes[i].begin = start;
			result.nodes[i].end = static_cast<uint32_t>(result.nodes.size());
		}
		return result;
	}
}
