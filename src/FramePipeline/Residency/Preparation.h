#pragma once

#include "Policy.h"
#include "FramePipeline/Sources/StaticSources.h"

#include <atomic>
#include <thread>

namespace FramePipeline::Residency
{
	struct PreparedGeometry
	{
		Canonical data;
		std::vector<std::uint16_t> narrow;
		Decode decoded{ Decode::Shape };
		bool allocationFailed{};
	};

	/** @brief One render-owner producer/consumer and one CPU-only preparation worker. */
	class Preparation
	{
	public:
		static constexpr std::size_t kSlots = 32;
		static constexpr std::size_t kRetainedInputBytes = 4u << 20;
		static constexpr std::size_t kRetainedOutputBytes = 4u << 20;
		static constexpr std::uint64_t kMaxAge = 8;

		Preparation() = default;
		Preparation(const Preparation&) = delete;
		Preparation& operator=(const Preparation&) = delete;
		~Preparation() { Stop(); }

		[[nodiscard]] bool Start(IndexStorage mode) noexcept
		{
			if (worker.joinable())
				return false;
			storage = mode;
			stopping.store(false, std::memory_order_relaxed);
			try {
				worker = std::thread([this, mode] { Run(mode); });
				return true;
			} catch (...) {
				stopping.store(true, std::memory_order_relaxed);
				return false;
			}
		}

		/// Never called in the per-draw path. Worker frees all retained bytes before exit.
		void Stop() noexcept
		{
			if (!worker.joinable())
				return;
			stopping.store(true, std::memory_order_release);
			Signal();
			worker.join();
		}

		/// Entries may complete late, across scene-plan publication misses.
		void Expire(std::uint64_t frame) noexcept
		{
			for (auto& slot : slots) {
				const auto seen = slot.phase.load(std::memory_order_acquire);
				if (Active(seen) && frame > slot.frame && frame - slot.frame > kMaxAge)
					Discard(slot);
			}
		}

		void Cancel(SourceKey key) noexcept
		{
			for (auto& slot : slots)
				if (Active(slot.phase.load(std::memory_order_acquire)) && slot.key == key)
					Discard(slot);
		}

		void CancelAll() noexcept
		{
			for (auto& slot : slots)
				Discard(slot);
		}

		[[nodiscard]] QueueResult Queue(const Sources::Snapshot& source, Budget& budget, const Limits& caps) noexcept
		{
			if (!worker.joinable())
				return QueueResult::Disabled;
			if (!source || !SourcePayload::From(*source).Valid() || !budget.frame || caps.indexStorage != storage)
				return QueueResult::Source;
			const auto mesh = source->mesh;
			if (mesh.indexCount > std::min(caps.maxMeshIndices, caps.indices))
				return QueueResult::Range;
			const auto input = mesh.Bytes();
			// Includes transient remap, CPU canonical R32 even in Typed16 mode, and padded R16.
			const auto output = sizeof(Position) * std::min(mesh.vertexCount, mesh.indexCount) +
				sizeof(Word) * (std::size_t{ mesh.vertexCount } + mesh.indexCount) + (caps.indexStorage == IndexStorage::Structured32 ? 0u :
					sizeof(std::uint16_t) * IndexStorageCount(mesh.indexCount, caps.indexStorage));
			std::size_t retainedInput = 0, retainedOutput = 0;
			Slot* free = nullptr;
			for (auto& slot : slots) {
				const auto seen = slot.phase.load(std::memory_order_acquire);
				if (seen == Phase::Empty) {
					if (!free)
						free = &slot;
					continue;
				}
				if (Active(seen) && slot.key == source->id)
					return slot.identity == source.get() ? QueueResult::Pending : QueueResult::Source;
				retainedInput += slot.inputBytes;
				retainedOutput += slot.outputBytes;
			}
			if (!free || input > kRetainedInputBytes - retainedInput || output > kRetainedOutputBytes - retainedOutput)
				return QueueResult::Busy;
			if (!budget.Scan(caps, input))
				return QueueResult::ScanBudget;

			free->key = source->id;
			free->identity = source.get();
			free->frame = budget.frame;
			free->inputBytes = input;
			free->outputBytes = output;
			free->source = source;
			free->phase.store(Phase::Queued, std::memory_order_release);
			Signal();
			return QueueResult::Queued;
		}

		/// Borrow until the next render-owner operation that expires or completes this source.
		[[nodiscard]] const PreparedGeometry* Find(const Sources::Snapshot& source) const noexcept
		{
			if (source)
				for (const auto& slot : slots)
					if (slot.phase.load(std::memory_order_acquire) == Phase::Ready &&
					    slot.key == source->id && slot.identity == source.get())
						return &slot.ready;
			return nullptr;
		}

		void Finish(const PreparedGeometry* ready) noexcept
		{
			for (auto& slot : slots)
				if (&slot.ready == ready) {
					Discard(slot);
					break;
				}
		}

	private:
		enum class Phase : Word { Empty, Queued, Running, Ready, Discard };
		static_assert(std::atomic<Phase>::is_always_lock_free);

		struct Slot
		{
			std::atomic<Phase> phase{};
			SourceKey key;
			const Sources::StaticSource* identity{};  // Compare only. The slot snapshot owns these bytes.
			std::uint64_t frame{};
			std::size_t inputBytes{}, outputBytes{};
			Sources::Snapshot source;
			PreparedGeometry ready;
		};

		static constexpr bool Active(Phase phase) noexcept
		{
			return phase != Phase::Empty && phase != Phase::Discard;
		}

		void Signal() noexcept
		{
			wake.fetch_add(1, std::memory_order_release);
			wake.notify_one();
		}

		void Discard(Slot& slot) noexcept
		{
			auto seen = slot.phase.load(std::memory_order_acquire);
			while (Active(seen)) {
				if (slot.phase.compare_exchange_strong(seen, Phase::Discard, std::memory_order_acq_rel)) {
					Signal();
					return;
				}
			}
		}

		/// Worker-only. Release memory before returning ownership of the slot.
		static void Recycle(Slot& slot) noexcept
		{
			slot.ready = PreparedGeometry{};
			slot.source.reset();
			slot.phase.store(Phase::Empty, std::memory_order_release);
		}

		static void Prepare(Slot& slot, IndexStorage mode) noexcept
		{
			try {
				auto& result = slot.ready;
				result.decoded = BuildCanonical(SourcePayload::From(*slot.source), result.data);
				if (result.decoded == Decode::Ready && mode != IndexStorage::Structured32 &&
				    !BuildResidentIndex16(result.data, result.narrow))
					result.decoded = Decode::IndexRange;
			} catch (...) {
				slot.ready.allocationFailed = true;
			}
			auto running = Phase::Running;
			if (!slot.phase.compare_exchange_strong(running, Phase::Ready, std::memory_order_release))
				Recycle(slot);
		}

		void Run(IndexStorage mode) noexcept
		{
			while (!stopping.load(std::memory_order_acquire)) {
				const auto before = wake.load(std::memory_order_acquire);
				Slot* oldest = nullptr;
				for (auto& slot : slots) {
					const auto seen = slot.phase.load(std::memory_order_acquire);
					if (seen == Phase::Discard)
						Recycle(slot);
					else if (seen == Phase::Queued && (!oldest || slot.frame < oldest->frame))
						oldest = &slot;
				}
				if (oldest) {
					auto queued = Phase::Queued;
					if (oldest->phase.compare_exchange_strong(queued, Phase::Running, std::memory_order_acquire))
						Prepare(*oldest, mode);
				} else if (!stopping.load(std::memory_order_acquire)) {
					wake.wait(before, std::memory_order_acquire);
				}
			}
			for (auto& slot : slots)
				Recycle(slot);
		}

		std::array<Slot, kSlots> slots;
		std::atomic_uint64_t wake{};
		std::atomic_bool stopping{ true };
		IndexStorage storage{};
		std::thread worker;
	};
}
