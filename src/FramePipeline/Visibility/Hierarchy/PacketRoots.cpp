#include "PacketRoots.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>

namespace FramePipeline::Visibility::Hierarchy
{
	namespace
	{
		constexpr double MaxInput = 0x1p30;
		constexpr double Envelope = 0x1p-44;
		constexpr float Infinity = std::numeric_limits<float>::infinity();

		bool Bounded(float value) noexcept
		{
			const auto magnitude = std::bit_cast<Word>(value) & 0x7fffffffu;
			return magnitude == 0u || (magnitude >= 0x00800000u && magnitude <= 0x4e800000u);
		}

		struct Bounds
		{
			std::array<double, 3> low{ MaxInput, MaxInput, MaxInput };
			std::array<double, 3> high{ -MaxInput, -MaxInput, -MaxInput };
			std::array<double, 3> mass{};

			bool Add(const Residency::Bound& box, const World& world) noexcept
			{
				if (world[12] || world[13] || world[14] || world[15] != 0x3f800000)
					return false;
				std::array<double, 3> lowLocal{}, highLocal{};
				for (Word i = 0; i < lowLocal.size(); ++i) {
					if (!Bounded(box.low[i]) || !Bounded(box.high[i]) || box.low[i] > box.high[i])
						return false;
					lowLocal[i] = box.low[i];
					highLocal[i] = box.high[i];
				}
				for (Word row = 0; row < low.size(); ++row) {
					const auto translation = std::bit_cast<float>(world[row * 4 + 3]);
					if (!Bounded(translation))
						return false;
					double minimum = translation, maximum = translation, magnitude = std::abs(double(translation));
					for (Word col = 0; col < lowLocal.size(); ++col) {
						const auto coefficient = std::bit_cast<float>(world[row * 4 + col]);
						if (!Bounded(coefficient))
							return false;
						const double a = coefficient * lowLocal[col], b = coefficient * highLocal[col];
						minimum += (std::min)(a, b);
						maximum += (std::max)(a, b);
						magnitude += (std::max)(std::abs(a), std::abs(b));
					}
					const double pad = Envelope * (std::max)(1.0, magnitude);
					low[row] = (std::min)(low[row], minimum - pad);
					high[row] = (std::max)(high[row], maximum + pad);
					mass[row] = (std::max)(mass[row], magnitude + pad);
				}
				return true;
			}

			bool Pack(PacketRoot& root) const noexcept
			{
				for (Word i = 0; i < low.size(); ++i) {
					root.low[i] = std::nextafter(static_cast<float>(low[i]), -Infinity);
					root.high[i] = std::nextafter(static_cast<float>(high[i]), Infinity);
					root.mass[i] = std::nextafter(static_cast<float>(mass[i]), Infinity);
					if (!Bounded(root.low[i]) || !Bounded(root.high[i]) || !Bounded(root.mass[i]) ||
						root.mass[i] < (std::max)(std::abs(root.low[i]), std::abs(root.high[i])))
						return false;
				}
				return true;
			}
		};
	}

	RootStats BuildPacketRoots(const ScenePlan& plan, const PageUpload& live, std::span<PacketRoot> roots) noexcept
	{
		const auto& size = plan.size;
		if (!live.AvailableFor(plan) || size.packets > roots.size() || size.packets > size.instances || size.instances > kMaxInstances)
			return {};
		std::ranges::fill(roots.first(size.packets), PacketRoot{});
		const auto& bounds = live.BoundsFor(plan);
		const auto& worlds = live.WorldsFor(plan);
		RootStats result;
		for (Word i = 0; i < size.packets; ++i) {
			const auto& packet = plan.packets[i];
			if (packet.count < MinRootOwners || packet.count > kPacketWidth || packet.first >= size.instances ||
				packet.count > size.instances - packet.first)
				continue;
			Bounds box;
			Word residents{}, indices{};
			bool valid = true;
			for (Word k = packet.first; k < packet.first + packet.count; ++k) {
				const auto& leaf = bounds[k];
				if (!leaf.count)
					continue;
				if (leaf.count > kMaxMeshIndices || leaf.count % 3 || !box.Add(leaf, worlds[k])) {
					valid = false;
					break;
				}
				++residents;
				indices += leaf.count;
			}
			auto& root = roots[i];
			if (!valid || residents < MinRootOwners || !box.Pack(root))
				continue;
			root.first = packet.first;
			root.count = packet.count;
			root.ready = 1u;
			++result.roots;
			result.residentOwners += residents;
			result.residentIndices += indices;
		}
		return result;
	}
}
