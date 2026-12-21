#pragma once

#include "StaticSources.h"
#include "ResourceWriteFilter.h"
#include "RendererPublicationFilter.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>

namespace FramePipeline::Sources
{
	struct NativeBinding
	{
		const void* renderer{};
		const void* vb{};
		const void* ib{};
	};

	struct StoreReport
	{
		std::uint64_t epoch{}, published{}, retired{}, written{}, capped{}, aliases{};
		std::size_t entries{}, leasedBytes{}, leasedSources{};
		std::uint64_t byteCapped{}, countCapped{}, serialCapped{};
	};

	class Store
	{
		struct Budget
		{
			std::atomic_size_t bytes{};
			std::atomic_size_t sources{};
		};

		struct Charge
		{
			explicit Charge(std::shared_ptr<Budget> budget, std::size_t bytes) :
				budget(std::move(budget)), bytes(bytes) {}

			~Charge()
			{
				budget->bytes.fetch_sub(bytes, std::memory_order_relaxed);
				budget->sources.fetch_sub(1, std::memory_order_relaxed);
			}

			const std::shared_ptr<Budget> budget;
			const std::size_t bytes;
		};

		struct Payload
		{
			explicit Payload(const std::shared_ptr<Budget>& budget, std::size_t bytes) : charge(budget, bytes) {}

			Charge charge;
			StaticSource source;
		};

		struct Entry
		{
			SourceId id;
			NativeBinding native;
			std::shared_ptr<const void> pins;
			Snapshot source;
		};

	public:
		using Draft = std::shared_ptr<StaticSource>;
		enum class PublishFailure { InvalidPayload, Retired };

		explicit Store(std::size_t byteLimit = MaxSourceBytes, std::size_t countLimit = MaxSources,
			bool compactPositions = false, bool filterRendererMisses = false) :
			byteLimit_(byteLimit), countLimit_((std::min)(countLimit, MaxSources)),
			compactPositions_(compactPositions), filterRendererMisses_(filterRendererMisses) {}

		std::uint64_t Open() noexcept
		{
			std::scoped_lock lock(mutex_);
			if (nextEpoch_ == UINT64_MAX)
				return 0;
			if (!report_.epoch)
				report_.epoch = ++nextEpoch_;
			epoch_.store(report_.epoch, std::memory_order_release);
			return report_.epoch;
		}

		std::uint64_t Epoch() const noexcept { return epoch_.load(std::memory_order_acquire); }
		bool HasEntries() const noexcept { return hasEntries_.load(std::memory_order_acquire); }

		Draft Begin(std::uint64_t epoch, NativeBinding native, Mesh mesh, const std::shared_ptr<const void>& pins)
		{
			if (!mesh.Valid() || !pins || !native.renderer || !native.vb || !native.ib || native.vb == native.ib)
				return {};
			Entry previous, failed, aliasedVb, aliasedIb;
			std::shared_ptr<Payload> payload;
			{
				std::scoped_lock lock(mutex_);
				if (!epoch || epoch != report_.epoch)
					return {};
				// Retire an earlier renderer receipt even when the new copy runs
				// out of budget. Pins prevent buffer address reuse meanwhile.
				previous = Remove(native.renderer);
				if (const auto alias = buffers_.find(native.vb); alias != buffers_.end())
					aliasedVb = Remove(alias->second);
				if (const auto alias = buffers_.find(native.ib); alias != buffers_.end())
					aliasedIb = Remove(alias->second);
				if (aliasedVb.id || aliasedIb.id) {
					++report_.aliases;
					return {};
				}
				const auto bytes = compactPositions_ ?
					std::size_t{ mesh.vertexCount } * XYZBytes + mesh.IndexBytes() : mesh.Bytes();
				const bool byteFull = bytes > byteLimit_ || budget_->bytes.load(std::memory_order_relaxed) > byteLimit_ - bytes;
				const bool countFull = budget_->sources.load(std::memory_order_relaxed) >= countLimit_;
				if (byteFull || countFull || nextSerial_ == UINT64_MAX) {
					++report_.capped;
					report_.byteCapped += byteFull;
					report_.countCapped += countFull;
					report_.serialCapped += nextSerial_ == UINT64_MAX;
					return {};
				}
				payload = std::make_shared<Payload>(budget_, bytes);
				budget_->bytes.fetch_add(bytes, std::memory_order_relaxed);
				budget_->sources.fetch_add(1, std::memory_order_relaxed);
				const SourceId id{ epoch, ++nextSerial_ };
				payload->source.id = id;
				payload->source.mesh = mesh;
				payload->source.compactPositions = compactPositions_;
				try {
					entries_.emplace(native.renderer, Entry{ id, native, pins, {} });
					buffers_.emplace(native.vb, native.renderer);
					writeFilter_.Add(native.vb);
					buffers_.emplace(native.ib, native.renderer);
					writeFilter_.Add(native.ib);
				} catch (...) {
					failed = Remove(native.renderer);
					throw;
				}
				hasEntries_.store(true, std::memory_order_release);
			}
			return Draft(payload, &payload->source);
		}

		bool Publish(const void* renderer, Draft&& draft, PublishFailure* failure = nullptr) noexcept
		{
			if (!draft || draft->compactPositions != compactPositions_ || draft->vertices.size() != draft->PayloadVertexBytes() ||
				!IndicesFit(draft->indices, draft->mesh)) {
				if (failure)
					*failure = PublishFailure::InvalidPayload;
				return false;
			}
			std::scoped_lock lock(mutex_);
			const auto entry = entries_.find(renderer);
			if (entry == entries_.end() || entry->second.id != draft->id || entry->second.source) {
				if (failure)
					*failure = PublishFailure::Retired;
				return false;
			}
			if (filterRendererMisses_)
				renderers_.Publish(renderer);
			entry->second.source = std::move(draft);
			++report_.published;
			return true;
		}

		void Cancel(const void* renderer, SourceId id) noexcept
		{
			Entry retired;
			{
				std::scoped_lock lock(mutex_);
				const auto entry = entries_.find(renderer);
				if (entry != entries_.end() && entry->second.id == id && !entry->second.source)
					retired = Remove(renderer);
			}
		}

		void Drop(const void* renderer) noexcept
		{
			Entry retired;
			{
				std::scoped_lock lock(mutex_);
				retired = Remove(renderer);
			}
		}

		void Write(const void* resource) noexcept
		{
			if (!resource || !HasEntries() || !writeFilter_.MayContain(resource))
				return;
			Entry retired;
			{
				std::scoped_lock lock(mutex_);
				const auto binding = buffers_.find(resource);
				if (binding != buffers_.end()) {
					retired = Remove(binding->second);
					++report_.written;
				}
			}
		}

		Snapshot Acquire(const void* renderer, bool* negative = nullptr) const noexcept
		{
			if (negative)
				*negative = false;
			if (filterRendererMisses_ && !renderers_.MayContain(renderer)) {
				if (negative)
					*negative = true;
				return {};
			}
			std::scoped_lock lock(mutex_);
			const auto entry = entries_.find(renderer);
			return entry == entries_.end() ? Snapshot{} : entry->second.source;
		}

		[[nodiscard]] SourceId IdentifyCpuDraw(const DrawWitness& draw) const noexcept
		{
			std::scoped_lock lock(mutex_);
			const auto entry = entries_.find(draw.renderer);
			if (entry == entries_.end() || !entry->second.source ||
			    entry->second.native.vb != draw.vb || entry->second.native.ib != draw.ib ||
			    !MatchesWholeShape(draw, entry->second.source->mesh))
				return {};
			return entry->second.id;
		}

		bool Current(const Snapshot& snapshot, const DrawWitness& draw) const noexcept
		{
			if (!snapshot || !MatchesWholeShape(draw, snapshot->mesh) || snapshot->id.deviceEpoch != Epoch())
				return false;
			std::scoped_lock lock(mutex_);
			const auto entry = entries_.find(draw.renderer);
			return entry != entries_.end() && entry->second.source == snapshot &&
				entry->second.native.vb == draw.vb && entry->second.native.ib == draw.ib;
		}

		void Close() noexcept
		{
			decltype(entries_) retired;
			{
				std::scoped_lock lock(mutex_);
				epoch_.store(0, std::memory_order_release);
				hasEntries_.store(false, std::memory_order_release);
				report_.retired += entries_.size();
				report_.epoch = 0;
				entries_.swap(retired);
				buffers_.clear();
				writeFilter_.Clear();
			}
		}

		StoreReport Read() const noexcept
		{
			std::scoped_lock lock(mutex_);
			auto out = report_;
			out.entries = entries_.size();
			out.leasedBytes = budget_->bytes.load(std::memory_order_relaxed);
			out.leasedSources = budget_->sources.load(std::memory_order_relaxed);
			return out;
		}

	private:
		// Transfer ownership to a caller-local Entry before unlocking. Releasing
		// a native COM pin can enter D3D and must occur outside the store lock.
		Entry Remove(const void* renderer) noexcept
		{
			const auto entry = entries_.find(renderer);
			if (entry == entries_.end())
				return {};
			Entry old = std::move(entry->second);
			if (buffers_.erase(old.native.vb))
				writeFilter_.Remove(old.native.vb);
			if (buffers_.erase(old.native.ib))
				writeFilter_.Remove(old.native.ib);
			entries_.erase(entry);
			hasEntries_.store(!entries_.empty(), std::memory_order_release);
			++report_.retired;
			return old;
		}

		const std::size_t byteLimit_;
		const std::size_t countLimit_;
		const bool compactPositions_;
		const bool filterRendererMisses_;
		const std::shared_ptr<Budget> budget_ = std::make_shared<Budget>();
		mutable std::mutex mutex_;
		std::unordered_map<const void*, Entry> entries_;
		std::unordered_map<const void*, const void*> buffers_;
		ResourceWriteFilter writeFilter_;
		RendererPublicationFilter renderers_;
		std::uint64_t nextEpoch_{}, nextSerial_{};
		std::atomic_uint64_t epoch_{};
		std::atomic_bool hasEntries_{};
		StoreReport report_;
	};
}
