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
		Word available{}, stale{}, rebased{}, sliceChecks{}, reusedChecks{};
		SceneGeneration borrowed{};

		[[nodiscard]] bool AvailableFor(const ScenePlan& plan) const noexcept
		{
			return !borrowed.Valid() || (borrowed == plan.stamp && plan.PageImage());
		}
		[[nodiscard]] const auto& BoundsFor(const ScenePlan& plan) const noexcept
		{
			return borrowed.Valid() ? plan.bounds : bounds;
		}
		[[nodiscard]] const auto& WorldsFor(const ScenePlan& plan) const noexcept
		{
			return borrowed.Valid() ? plan.PageImage()->worlds : worlds;
		}

		/** @brief Retain valid atlas ranges. Lost members produce zero counts and cannot be drawn. */
		template <class Atlas>
		[[nodiscard]] bool Prepare(const ScenePlan& plan, const SceneGeneration& current, const Translation& origin,
			Atlas& atlas, Timeline::Ticket ticket) noexcept
		{
			available = stale = rebased = sliceChecks = reusedChecks = 0;
			borrowed = {};
			const auto& size = plan.size;
			if (!ticket || !plan.stamp.Precedes(current) || !size.instances || size.instances > kMaxInstances ||
			    !size.packets || size.packets > size.instances || !size.chunks || size.chunks > kMaxChunks ||
			    !size.indices || size.indices > kMaxIndices)
				return false;
			const auto views = atlas.Borrow();
			if (views.arena != current.arena)
				return false;
			const auto touch = [&](const Slice& slice) {
				++sliceChecks;
				const auto& box = slice.bound;
				return slice.arena == current.arena && slice.positionBase < views.positionCapacity &&
				       slice.vertexCount <= views.positionCapacity - slice.positionBase &&
				       box.first < views.indexCapacity && box.count <= views.indexCapacity - box.first &&
				       atlas.Touch(slice, ticket.serial);
			};
			const auto* image = plan.PageImage();
			std::array<bool, kMaxInstances> retained;
			if (image) {
				bool allRetained = true;
				for (Word i = 0; i < image->groups; ++i) {
					retained[i] = touch(plan.rows[image->representative[i]].slice);
					allRetained &= retained[i];
				}
				reusedChecks = size.instances - image->groups;
				if (allRetained && (!image->hasOrigin || (image->uniformOrigin && image->origin == origin))) {
					borrowed = plan.stamp;
					available = size.instances;
					return true;
				}
			}
			for (Word i = 0; i < size.instances; ++i) {
				const auto& row = plan.rows[i];
				if (!(image ? retained[image->group[i]] : touch(row.slice))) {
					++stale;
					bounds[i] = {};
					worlds[i] = {};
					continue;
				}
				++available;
				bounds[i] = row.slice.bound;
				worlds[i] = PredictWorld(row, origin);
				rebased += worlds[i] != row.world;
			}
			return available != 0;
		}

		[[nodiscard]] bool Matches(const ScenePlan& plan, Word index, const RenderProxy& live) const noexcept
		{
			return AvailableFor(plan) && index < plan.size.instances && BoundsFor(plan)[index].count &&
			       plan.Matches(index, live, WorldsFor(plan)[index]);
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
