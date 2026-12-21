#include "RenderProxy.h"

#include <algorithm>
#include <new>

#include <immintrin.h>

namespace FramePipeline
{
	namespace
	{
		bool ValidFloat(Word bits) noexcept
		{
			const auto magnitude = bits & 0x7fffffffu;
			return !magnitude || (magnitude >= 0x00800000u && magnitude < 0x7f800000u);
		}

		bool Valid(const RenderProxy& proxy, const SceneGeneration& stamp) noexcept
		{
			const auto& geo = proxy.slice;
			const auto& bounds = geo.bound;
			if (!proxy.ordinal || !proxy.depthEpoch || !proxy.material.Valid() ||
			    !geo || !geo.source || geo.arena != stamp.arena || geo.source.deviceEpoch != stamp.device ||
			    !geo.vertexCount || geo.vertexCount > 65535 || geo.positionBase > kMissing - geo.vertexCount ||
			    !bounds.count || bounds.count > kMaxMeshIndices || bounds.count % 3 || bounds.first > kMissing - bounds.count)
				return false;
			for (Word i = 0; i < 3; ++i)
				if (!Residency::OrdinaryFloat(bounds.low[i]) || !Residency::OrdinaryFloat(bounds.high[i]) ||
				    bounds.low[i] > bounds.high[i])
					return false;
			return std::ranges::all_of(proxy.world, ValidFloat) && proxy.world[12] == 0 &&
			       proxy.world[13] == 0 && proxy.world[14] == 0 && proxy.world[15] == 0x3f800000 &&
			       (!proxy.canRebase || (std::ranges::all_of(proxy.origin, ValidFloat) &&
			                            std::ranges::all_of(proxy.absolute, ValidFloat)));
		}

		// In the common case camera-relative translations change on every frame.
		// The lookup is keyed on the exact absolute placement. A hash never proves equality.
		Word Slot(const RenderProxy& row) noexcept
		{
			static_assert(std::has_single_bit(ScenePlan::kBuckets));
			const auto& s = row.slice;
			Serial hash = s.source.serial ^ std::rotl(s.version, 19) ^ std::rotl(row.material.shader, 31);
			for (Word i = 0; i < 3; ++i) {
				const Word t = row.canRebase ? row.absolute[i] : row.world[i * 4 + 3];
				hash ^= (static_cast<Serial>(row.world[i * 5]) << 32) | t;
				hash = std::rotl(hash * 0x9E3779B185EBCA87ull, 23);
			}
			return static_cast<Word>(hash ^ (hash >> 32)) & (ScenePlan::kBuckets - 1);
		}

		bool SamePlacement(const RenderProxy& a, const RenderProxy& b) noexcept
		{
			if (a.slice.source != b.slice.source || a.slice.arena != b.slice.arena ||
			    a.slice.version != b.slice.version || a.material != b.material || a.canRebase != b.canRebase)
				return false;
			if (!a.canRebase)
				return a.world == b.world;
			if (a.absolute != b.absolute)
				return false;
			for (Word axis = 0; axis < 3; ++axis)
				for (Word col = 0; col < 3; ++col)
					if (a.world[axis * 4 + col] != b.world[axis * 4 + col])
						return false;
			return true;
		}

		void Insert(ScenePlan& plan, Word index) noexcept
		{
			const auto& value = plan.rows[index];
			const auto start = Slot(value);
			for (Word probe = 0; probe < ScenePlan::kProbes; ++probe) {
				auto& item = plan.table[(start + probe) & (ScenePlan::kBuckets - 1)];
				if (item == kMissing) {
					item = index;
					return;
				}
				if (SamePlacement(plan.rows[item], value))
					return;
			}
			++plan.stats.collisions;
		}

		bool PrepareImage(const ScenePlan& output, std::unique_ptr<PreparedPageImage>& storage, const std::atomic_bool& stop) noexcept
		{
			if (!storage) {
				storage.reset(new (std::nothrow) PreparedPageImage);
				if (!storage)
					return false;
			}
			auto& image = *storage;
			std::array<Word, ScenePlan::kBuckets> groups;
			groups.fill(kMissing);
			image.groups = 0;
			image.hasOrigin = false;
			image.uniformOrigin = true;
			for (Word i = 0; i < output.size.instances; ++i) {
				if ((i & 31u) == 0 && stop.load(std::memory_order_relaxed))
					return false;
				const auto& row = output.rows[i];
				image.worlds[i] = row.world;
				if (row.canRebase) {
					if (!image.hasOrigin) {
						image.origin = row.origin;
						image.hasOrigin = true;
					} else if (image.origin != row.origin) {
						image.uniformOrigin = false;
					}
				}
				const auto& slice = row.slice;
				const auto key = slice.source.serial ^ std::rotl(slice.version, 19);
				const auto start = static_cast<Word>((key * 0x9E3779B185EBCA87ull) >> 32);
				Word found = kMissing;
				for (Word probe = 0; probe < ScenePlan::kProbes; ++probe) {
					auto& at = groups[(start + probe) & (ScenePlan::kBuckets - 1)];
					if (at == kMissing) {
						at = image.groups++;
						image.representative[at] = i;
					}
					if (output.rows[image.representative[at]].slice == slice) {
						found = at;
						break;
					}
				}
				if (found == kMissing)
					return false;
				image.group[i] = found;
			}
			return image.groups != 0;
		}
	}

	Word ScenePlan::Find(const RenderProxy& current) const noexcept
	{
		const auto start = Slot(current);
		for (Word probe = 0; probe < kProbes; ++probe) {
			const auto index = table[(start + probe) & (kBuckets - 1)];
			if (index >= size.instances)
				break;
			if (SamePlacement(rows[index], current))
				return index;
		}
		return kMissing;
	}

	Word ScenePlan::FindPacketHead(const RenderProxy& current) const noexcept
	{
		if (!headsEnabled || !current.ordinal || !current.bucket)
			return kMissing;
		const auto last = rows.begin() + size.instances;
		const auto exact = std::lower_bound(rows.begin(), last, current.ordinal,
			[](const RenderProxy& previous, Word ordinal) { return previous.ordinal < ordinal; });
		if (exact != last && exact->ordinal == current.ordinal) {
			const auto i = static_cast<Word>(exact - rows.begin());
			const auto& range = packets[packetFor[i]];
			if (range.count >= 2 && range.first == i && SamePlacement(*exact, current))
				return i;
		}

		// If one or more ordinals moved, use the nearest head of this exact placement.
		const auto representative = Find(current);
		if (representative == kMissing)
			return kMissing;
		const auto end = packetHeads.begin() + indexedHeads;
		const auto after = std::lower_bound(packetHeads.begin(), end, current.ordinal,
			[&](const Head& head, Word ordinal) {
				return head.representative < representative ||
				       (head.representative == representative && rows[head.owner].ordinal < ordinal);
			});
		const auto right = after != end && after->representative == representative ? after->owner : kMissing;
		if (after != packetHeads.begin()) {
			const auto& before = *(after - 1);
			if (before.representative == representative &&
			    (right == kMissing || current.ordinal - rows[before.owner].ordinal <= rows[right].ordinal - current.ordinal))
				return before.owner;
		}
		return right;
	}

	bool ScenePlan::Matches(Word index, const RenderProxy& current, const World& uploaded) const noexcept
	{
		return index < size.instances && rows[index].slice == current.slice &&
		       rows[index].material == current.material && uploaded == current.world;
	}

	World PredictWorld(const RenderProxy& proxy, const Translation& currentOrigin) noexcept
	{
		World world = proxy.world;
		if (!proxy.canRebase || currentOrigin == proxy.origin || !std::ranges::all_of(currentOrigin, ValidFloat))
			return world;

		// Use a single rounded subtraction per component. Preserve the caller's sticky flags.
		const auto status = _mm_getcsr();
		if ((status & 0x7f80u) != 0x1f80u)
			return world;
		for (Word axis = 0; axis < 3; ++axis) {
			const auto absolute = _mm_set_ss(std::bit_cast<float>(proxy.absolute[axis]));
			const auto eye = _mm_set_ss(std::bit_cast<float>(currentOrigin[axis]));
			world[axis * 4 + 3] = std::bit_cast<Word>(_mm_cvtss_f32(_mm_sub_ss(absolute, eye)));
		}
		_mm_setcsr(status);
		return std::ranges::all_of(world, ValidFloat) ? world : proxy.world;
	}

	bool PrepareScene::operator()(const SceneSnapshot& input, ScenePlan& output,
		const std::atomic_bool& stop) const noexcept
	{
		output.stamp = {};
		output.size = {};
		output.stats = {};
		output.detached = {};
		output.materialCount = 0;
		output.indexedHeads = 0;
		output.headsEnabled = false;
		if (output.image)
			output.image->ready = false;
		if (stop.load(std::memory_order_relaxed) || !input.stamp.Valid() || input.count > input.rows.size() ||
		    !input.packetLimits.Valid())
			return false;
		output.table.fill(kMissing);

		auto& size = output.size;
		Word last = 0;
		bool fence = true;
		for (Word i = 0; i < input.count; ++i) {
			if ((i & 31u) == 0 && stop.load(std::memory_order_relaxed))
				return false;
			const auto& row = input.rows[i];
			if (!Valid(row, input.stamp) || row.ordinal <= last) {
				fence = true;
				++output.stats.invalid;
				continue;
			}

			const auto& b = row.slice.bound;
			const auto count = (b.count + Residency::kChunkIndices - 1) / Residency::kChunkIndices;
			if (b.count > input.packetLimits.indices || b.count > kMaxIndices - size.indices ||
			    count > kMaxChunks - size.chunks) {
				fence = true;
				++output.stats.capacity;
				continue;
			}

			const Word owner = size.instances++;
			if (fence || !row.bucket || row.ordinal != last + 1 || output.rows[owner - 1].depthEpoch != row.depthEpoch ||
			    output.rows[owner - 1].bucket != row.bucket ||
			    output.rows[owner - 1].material != row.material ||
			    output.packets[size.packets - 1].count == input.packetLimits.owners ||
			    b.count > input.packetLimits.indices - output.packets[size.packets - 1].capacity)
				output.packets[size.packets++] = { owner, 0, size.indices, 0 };

			// Material runs preserve shader changes without a per-object texture table.
			if (!output.materialCount || output.materials[output.materialCount - 1] != row.material)
				output.materials[output.materialCount++] = row.material;
			auto& range = output.packets[size.packets - 1];
			++range.count;
			range.capacity += b.count;
			output.packetFor[owner] = size.packets - 1;
			output.rows[owner] = row;
			output.bounds[owner] = b;
			output.instances[owner] = { row.slice.positionBase, owner, row.slice.vertexCount, output.materialCount - 1 };
			for (Word index = 0; index < b.count; index += Residency::kChunkIndices)
				output.chunks[size.chunks++] = { owner, index, (std::min)(Residency::kChunkIndices, b.count - index), b.first + index };
			size.indices += b.count;
			Insert(output, owner);
			last = row.ordinal;
			fence = false;
		}
		for (Word i = 0; i < size.packets; ++i) {
			const auto members = output.packets[i].count;
			if (members == 1)
				++output.stats.singles;
			else
				output.stats.grouped += members;
		}
		if (stop.load(std::memory_order_relaxed))
			return false;
		if (input.packetLimits.indexHeads) {
			for (Word i = 0; i < size.packets; ++i) {
				const auto& range = output.packets[i];
				if (range.count < 2)
					continue;
				const auto head = range.first;
				const auto representative = output.Find(output.rows[head]);
				if (representative != kMissing)
					output.packetHeads[output.indexedHeads++] = { representative, head };
			}
			std::sort(output.packetHeads.begin(), output.packetHeads.begin() + output.indexedHeads,
				[](const ScenePlan::Head& a, const ScenePlan::Head& b) {
					return a.representative == b.representative ? a.owner < b.owner : a.representative < b.representative;
				});
			output.headsEnabled = true;
		}
		if (input.prepareImage && output.size.instances) {
			const auto ready = PrepareImage(output, output.image, stop);
			if (output.image)
				output.image->ready = ready;
		}
		if (stop.load(std::memory_order_relaxed))
			return false;
		if (input.detached && input.detached->cut == DiagnosticCut(input.stamp)) {
			output.detached = DetachedUtility::Build(*input.detached, stop,
				input.detached->reuseMeshes ? &meshReuse : nullptr);
			if (stop.load(std::memory_order_relaxed))
				return false;
		}
		output.stamp = input.stamp;
		return true;
	}
}
