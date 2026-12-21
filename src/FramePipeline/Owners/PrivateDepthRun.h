#pragma once

#include "FramePipeline/RenderProxy.h"
#include "UtilityPreviewMath.h"

#include <algorithm>
#include <array>
#include <span>
#include <utility>

namespace FramePipeline::Owners
{
	// Report effective state under the ordinary Utility capture guard. State
	// objects and the camera resource must be pinned by the caller. A null
	// raster, depth, or blend interface denotes the validated D3D default.
	struct PrivateDepthKey
	{
		Serial frame{}, scene{}, device{}, arena{}, provider{};
		Serial depth{}, bucket{}, cameraEpoch{}, shaderEpoch{};
		std::uintptr_t context{}, vertexShader{}, depthView{}, cameraBuffer{}, raster{}, depthState{}, blend{};
		Translation origin{};
		std::array<Word, 6> viewport{};
		Word cameraFirst{}, cameraCount{}, sampleMask{}, stencilReference{};

		bool operator==(const PrivateDepthKey&) const = default;

		[[nodiscard]] bool Valid() const noexcept
		{
			return frame && scene && device && arena && provider && depth && bucket && cameraEpoch && shaderEpoch &&
			       context && vertexShader && depthView && cameraBuffer && cameraCount >= 12 && (sampleMask & 1);
		}
	};

	enum class PrivateCollect
	{
		Rejected, Recorded, Ready
	};

	struct PrivateMember
	{
		RenderProxy draw{};
		Serial nativeReceipt{};
		Word ownerOrdinal{}, packet{ kMissing }, packetSize{}, lane{}, planOwner{}, nativeCount{};
		bool originalIssued{};
	};

	/** @brief Keep exact original observations locally until one private packet can be compared. */
	template <class Pins>
	class PrivateDepthRun
	{
	public:
		static constexpr Word Capacity = kPacketWidth;
		static constexpr Word MaxIndices = Capacity * kMaxMeshIndices;
		using Draws = std::span<const RenderProxy>;
		using Proofs = std::span<const Pins>;

		PrivateDepthRun() = default;
		PrivateDepthRun(const PrivateDepthRun&) = delete;
		PrivateDepthRun& operator=(const PrivateDepthRun&) = delete;

		/** @brief Call only after the actual saved DrawIndexed was issued once. */
		[[nodiscard]] PrivateCollect Observe(const PrivateDepthKey& key, const PrivateMember& member, Pins pins,
			Word indexBudget = MaxIndices) noexcept
		{
			if (comparing)
				return PrivateCollect::Rejected;
			if (!Valid(key, member, indexBudget)) {
				Reset();
				return PrivateCollect::Rejected;
			}
			if (count && !Continues(key, member, indexBudget))
				Reset();
			if (!count) {
				if (member.lane)
					return PrivateCollect::Rejected;
				shared = key;
				packet = member.packet;
				expected = member.packetSize;
				first = member.planOwner;
				budget = indexBudget;
			}
			draws[count] = member.draw;
			held[count++] = std::move(pins);
			indices += member.draw.slice.bound.count;
			lastOwner = member.ownerOrdinal;
			lastReceipt = member.nativeReceipt;
			return count == expected ? PrivateCollect::Ready : PrivateCollect::Recorded;
		}

		/** @brief Consume one complete actual range while the final private lease is held. */
		template <class Inspect>
		[[nodiscard]] bool Compare(const PrivateDepthKey& live, Inspect inspect) noexcept
		{
			if (comparing || count < 2 || count != expected)
				return false;
			comparing = true;
			const bool matched = shared == live &&
			                     inspect(packet, Draws(draws.data(), count), Proofs(held.data(), count), indices);
			comparing = false;
			Reset();
			return matched;
		}

		void Reset() noexcept
		{
			if (comparing)
				return;
			while (count)
				held[--count] = {};
			indices = 0;
		}

	private:
		static bool Valid(const PrivateDepthKey& key, const PrivateMember& member, Word indexBudget) noexcept
		{
			const auto& draw = member.draw;
			const auto count = draw.slice.bound.count;
			if (!key.Valid() || !member.originalIssued || !member.nativeReceipt || !member.ownerOrdinal ||
			    member.packet >= kMaxInstances || member.packetSize < 2 || member.packetSize > Capacity ||
			    member.lane >= member.packetSize || member.planOwner >= kMaxInstances ||
			    !draw.ordinal || draw.depthEpoch != key.depth || draw.bucket != key.bucket || draw.origin != key.origin ||
			    !draw.material.Valid() || draw.material.shader != key.shaderEpoch ||
			    !draw.slice || !draw.slice.source || draw.slice.source.deviceEpoch != key.device || draw.slice.arena != key.arena ||
			    !indexBudget || indexBudget > MaxIndices || count != member.nativeCount || count < 3 || count > kMaxMeshIndices ||
			    count % 3 || count > indexBudget)
				return false;
			return std::all_of(draw.world.begin(), draw.world.end(), OrdinaryWord) &&
			       draw.world[12] == 0 && draw.world[13] == 0 && draw.world[14] == 0 && draw.world[15] == 0x3F800000;
		}

		bool Continues(const PrivateDepthKey& key, const PrivateMember& member, Word indexBudget) const noexcept
		{
			const auto ordinal = draws[count - 1].ordinal;
			return shared == key && packet == member.packet && expected == member.packetSize &&
			       count < expected && member.lane == count && member.planOwner == first + count &&
			       member.draw.ordinal > ordinal && member.draw.ordinal - ordinal == 1 &&
			       member.ownerOrdinal > lastOwner && member.ownerOrdinal - lastOwner == 1 &&
			       member.nativeReceipt > lastReceipt && budget == indexBudget &&
			       member.draw.slice.bound.count <= budget - indices;
		}

		PrivateDepthKey shared{};
		std::array<RenderProxy, Capacity> draws{};
		std::array<Pins, Capacity> held{};
		Serial lastReceipt{};
		Word count{}, expected{}, packet{}, first{}, lastOwner{}, indices{}, budget{};
		bool comparing{};
	};
}
