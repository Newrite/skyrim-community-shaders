#pragma once

#include "Residency/Geometry.h"
#include "Detached/UtilityCapture.h"

#include <atomic>
#include <limits>
#include <memory>
#include <new>
#include <type_traits>

namespace FramePipeline
{
	using Word = std::uint32_t;
	using Serial = std::uint64_t;
	using World = std::array<Word, 16>;
	using Translation = std::array<Word, 3>;
	using Residency::Slice;

	inline constexpr Word kMaxInstances = 4096;
	inline constexpr Word kMaxIndices = 4u << 20;
	inline constexpr Word kMaxChunks = kMaxIndices / Residency::kChunkIndices + kMaxInstances;
	inline constexpr Word kPacketWidth = 32;
	inline constexpr Word kMissing = ~Word{};
	inline constexpr Word kTechnique = 0x2000;
	inline constexpr Word kMaxMeshIndices = 12288;
	static_assert(kMaxInstances < (1u << Residency::kLocalIndexBits) && kMaxChunks <= 65535);

	/** @brief Position-only depth needs no textures. The shader generation and fixed technique define its material. */
	struct DepthMaterial
	{
		Serial shader{};
		Word technique{};
		Word reserved{};
		[[nodiscard]] bool Valid() const noexcept { return shader && technique == kTechnique && !reserved; }
		friend bool operator==(const DepthMaterial&, const DepthMaterial&) = default;
	};

	/** @brief Only address-free values may cross the asynchronous boundary. */
	struct RenderProxy
	{
		Slice slice;
		DepthMaterial material;
		World world{};
		Translation absolute{};
		Translation origin{};
		Serial depthEpoch{}, bucket{};
		Word ordinal{};
		bool canRebase{};
	};
	static_assert(std::is_trivially_copyable_v<RenderProxy> && sizeof(World) == 64);

	struct SceneGeneration
	{
		Serial frame{}, scene{}, device{}, arena{};
		[[nodiscard]] bool Valid() const noexcept { return frame && scene && device && arena; }
		friend bool operator==(const SceneGeneration&, const SceneGeneration&) = default;
		[[nodiscard]] bool Precedes(const SceneGeneration& current) const noexcept
		{
			return Valid() && current.Valid() && frame == current.frame - 1 &&
			       scene == current.scene && device == current.device && arena == current.arena;
		}
	};

	struct PacketLimits
	{
		Word owners{ kPacketWidth }, indices{ kMaxIndices };
		bool indexHeads{};
		[[nodiscard]] bool Valid() const noexcept
		{
			return owners && owners <= kPacketWidth && indices >= 3 && indices <= kMaxIndices;
		}
	};
	inline constexpr PacketLimits kPrivatePacket{ 8, 16384, true };

	[[nodiscard]] inline DetachedScene::Cut DiagnosticCut(SceneGeneration stamp) noexcept
	{
		return { { stamp.device, stamp.scene }, stamp.frame, stamp.arena };
	}

	/** @brief Capture only successful draws. Ordinal gaps preserve rejected observations as packet fences. */
	struct SceneSnapshot
	{
		SceneGeneration stamp;
		Word count{}, dropped{};
		PacketLimits packetLimits;
		bool prepareImage{};
		std::array<RenderProxy, kMaxInstances> rows;
		std::unique_ptr<DetachedUtility::Capture> detached;

		[[nodiscard]] bool BeginDetached(bool reuseMeshes = false) noexcept
		{
			if (!detached)
				detached.reset(new (std::nothrow) DetachedUtility::Capture);
			if (!detached)
				return false;
			detached->cut = DiagnosticCut(stamp);
			detached->reuseMeshes = reuseMeshes;
			return true;
		}

		void Begin(SceneGeneration generation, PacketLimits limits = {}, bool image = false) noexcept
		{
			stamp = generation;
			packetLimits = limits;
			prepareImage = image;
			count = dropped = 0;
			if (detached) {
				while (detached->count)
					detached->rows[--detached->count].source.reset();
				detached->cut = {};
				detached->capped = detached->denied = 0;
			}
		}
		[[nodiscard]] bool Append(const RenderProxy& proxy) noexcept
		{
			if (count >= rows.size() || !proxy.ordinal ||
			    (count && rows[count - 1].ordinal >= proxy.ordinal)) {
				++dropped;
				return false;
			}
			rows[count++] = proxy;
			return true;
		}
	};

	/** @brief ABI shared by the GPU page selector, index scatter and tagged position shader. */
	struct InstanceRecord
	{
		Word firstPosition{}, world{}, vertices{}, material{};
	};
	struct IndexChunk
	{
		Word instance{}, first{}, count{}, source{};
	};
	struct Packet
	{
		Word first{}, count{}, start{}, capacity{};
	};
	struct Parameters
	{
		Word instances{}, chunks{}, packets{}, indices{};
	};
	static_assert(sizeof(InstanceRecord) == 16 && sizeof(IndexChunk) == 16 && sizeof(Packet) == 16 &&
	              sizeof(Parameters) == 16 && sizeof(DepthMaterial) == 16);

	struct PlanStats
	{
		Word invalid{}, capacity{}, singles{}, grouped{}, collisions{};
	};

	/** CPU-owned exact page data. It holds no renderer state, atlas pins or commands. */
	struct PreparedPageImage
	{
		std::array<World, kMaxInstances> worlds;
		std::array<Word, kMaxInstances> representative;
		std::array<Word, kMaxInstances> group;
		Translation origin{};
		Word groups{};
		bool ready{}, hasOrigin{}, uniformOrigin{};
	};

	/** @brief Prepared in frame order. A packet is a candidate until all of its current owners agree. */
	struct ScenePlan
	{
		static constexpr Word kBuckets = 2 * kMaxInstances;
		static constexpr Word kProbes = 24;
		static constexpr Word kArgumentBytes = 5 * sizeof(Word);
		SceneGeneration stamp;
		Parameters size;
		PlanStats stats;
		DetachedUtility::Result detached;
		std::array<RenderProxy, kMaxInstances> rows;
		std::array<Residency::Bound, kMaxInstances> bounds;
		std::array<InstanceRecord, kMaxInstances> instances;
		std::array<DepthMaterial, kMaxInstances> materials;
		std::array<IndexChunk, kMaxChunks> chunks;
		std::array<Packet, kMaxInstances> packets;
		std::array<Word, kMaxInstances> packetFor;
		std::array<Word, kBuckets> table;
		struct Head { Word representative{}, owner{}; };
		std::array<Head, kMaxInstances> packetHeads;
		Word indexedHeads{};
		bool headsEnabled{};
		Word materialCount{};

		[[nodiscard]] Word OwnerOffset(Word owner) const noexcept
		{
			return owner < size.instances ? owner * kArgumentBytes : kMissing;
		}
		[[nodiscard]] Word PacketOffset(Word packet) const noexcept
		{
			return packet < size.packets ? (size.instances + packet) * kArgumentBytes : kMissing;
		}
		[[nodiscard]] Word Find(const RenderProxy& current) const noexcept;
		[[nodiscard]] Word FindPacketHead(const RenderProxy& current) const noexcept;
		[[nodiscard]] bool Matches(Word index, const RenderProxy& current, const World& uploaded) const noexcept;
		[[nodiscard]] const PreparedPageImage* PageImage() const noexcept
		{
			return image && image->ready ? image.get() : nullptr;
		}

	private:
		friend struct PrepareScene;
		std::unique_ptr<PreparedPageImage> image;
	};

	/** @brief Pure CPU packet construction for Publication. This functor owns no native or GPU objects. */
	struct PrepareScene
	{
		[[nodiscard]] bool operator()(const SceneSnapshot& input, ScenePlan& output,
			const std::atomic_bool& stop) const noexcept;

	private:
		mutable DetachedUtility::MeshReuse meshReuse;
	};

	/** @brief Refresh camera-relative translation only. Compare the full result with the actual current upload. */
	[[nodiscard]] World PredictWorld(const RenderProxy& proxy, const Translation& currentOrigin) noexcept;
}
