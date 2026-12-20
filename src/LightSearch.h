#pragma once

#include <cstdint>

namespace LightSearch
{
	// Query one live, unfenced list. The backward chain is independent of
	// the forward chain. No node, offset or membership outlives this call.
	template <class Node, class Value>
	[[nodiscard]] inline bool Both(const Node* front, const Node* back, std::uint32_t count, Value* target) noexcept
	{
		for (auto pairs = count / 2; pairs; --pairs) {
			if (!front || !back)
				return false;
			if (front->element.get() == target || back->element.get() == target)
				return true;
			front = front->next;
			back = back->prev;
		}
		return (count & 1u) && front && front == back && front->element.get() == target;
	}
}
