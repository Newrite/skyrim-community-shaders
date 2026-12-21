#pragma once

#include "RenderProxy.h"
#include "Timeline.h"

namespace FramePipeline
{
	/** @brief One render-owner staging image. Never read or change the worker's immutable plan in place. */
	struct PageUpload
	{
		std::array<World, kMaxInstances> worlds;
		std::array<Residency::Bound, kMaxInstances> bounds;
		Word available{}, stale{}, rebased{};

		/** @brief Retain valid atlas ranges. Lost members produce zero counts and cannot be drawn. */
		template <class Atlas>
		[[nodiscard]] bool Prepare(const ScenePlan& plan, const SceneGeneration& current, const Translation& origin,
			Atlas& atlas, Timeline::Ticket ticket) noexcept
		{
			available = stale = rebased = 0;
			const auto& size = plan.size;
			if (!ticket || !plan.stamp.Precedes(current) || !size.instances || size.instances > kMaxInstances ||
			    !size.packets || size.packets > size.instances || !size.chunks || size.chunks > kMaxChunks ||
			    !size.indices || size.indices > kMaxIndices)
				return false;
			const auto views = atlas.Borrow();
			if (views.arena != current.arena)
				return false;
			for (Word i = 0; i < size.instances; ++i) {
				const auto& row = plan.rows[i];
				const auto& slice = row.slice;
				const auto& box = slice.bound;
				if (slice.arena != current.arena || slice.positionBase >= views.positionCapacity ||
				    slice.vertexCount > views.positionCapacity - slice.positionBase ||
				    box.first >= views.indexCapacity || box.count > views.indexCapacity - box.first ||
				    !atlas.Touch(slice, ticket.serial)) {
					++stale;
					bounds[i] = {};
					worlds[i] = {};
					continue;
				}
				++available;
				bounds[i] = box;
				worlds[i] = PredictWorld(row, origin);
				rebased += worlds[i] != row.world;
			}
			return available != 0;
		}

		[[nodiscard]] bool Matches(const ScenePlan& plan, Word index, const RenderProxy& live) const noexcept
		{
			return index < plan.size.instances && bounds[index].count && plan.Matches(index, live, worlds[index]);
		}

		/** @brief Validate a complete current run. Callers must still prove target and callback ownership. */
		[[nodiscard]] bool MatchesPacket(const ScenePlan& plan, Word packet, std::span<const RenderProxy> live) const noexcept
		{
			if (packet >= plan.size.packets || live.size() < 2)
				return false;
			const auto& range = plan.packets[packet];
			if (range.count != live.size() || !live[0].bucket || !live[0].depthEpoch || !live[0].ordinal)
				return false;
			for (Word i = 0; i < range.count; ++i) {
				const auto& draw = live[i];
				if (draw.bucket != live[0].bucket || draw.depthEpoch != live[0].depthEpoch ||
				    draw.ordinal < live[0].ordinal || draw.ordinal - live[0].ordinal != i ||
				    !Matches(plan, range.first + i, draw))
					return false;
			}
			return true;
		}
	};
}
