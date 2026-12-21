#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <mutex>

namespace UtilityFrame
{
	enum class CameraWriteStop { None, ExternalWrite, NewIdentity, Capacity };

	// One device, bounded initial enrollment. No D3D call occurs under the enrollment mutex.
	class CameraWriters
	{
	public:
		bool Admit(const void* resource) noexcept
		{
			if (!resource || Reason() != CameraWriteStop::None)
				return false;
			auto* entry = Find(resource);
			if (!entry) {
				const std::scoped_lock lock(enrollment_);
				entry = Find(resource);
				if (!entry) {
					if (sealed_.load()) {
						Stop(CameraWriteStop::NewIdentity);
						return false;
					}
					for (auto& empty : entries_) {
						if (!empty.identity.load()) {
							empty.identity.store(resource);
							entry = &empty;
							break;
						}
					}
					if (!entry) {
						Stop(CameraWriteStop::Capacity);
						return false;
					}
				}
			}
			if (entry->ready.load(std::memory_order_acquire))
				return Reason() == CameraWriteStop::None;
			// A writer that saw an empty catalog either still holds this count,
			// or observes the published identity before issuing its write.
			if (outstanding_.load())
				return false;
			entry->ready.store(true, std::memory_order_release);
			return Reason() == CameraWriteStop::None;
		}

		bool Seal() noexcept
		{
			const std::scoped_lock lock(enrollment_);
			if (Reason() != CameraWriteStop::None)
				return false;
			for (const auto& entry : entries_) {
				if (entry.ready.load(std::memory_order_acquire)) {
					// World snapshots the native pool before this publication. A writer
					// that saw its old empty catalog may still be in the original call.
					sealed_.store(true);
					return outstanding_.load() == 0;
				}
			}
			return false;
		}

		[[nodiscard]] bool BeginWrite(const void* destination) noexcept
		{
			if (!destination || Reason() != CameraWriteStop::None)
				return false;
			const bool sealed = sealed_.load();
			if (Find(destination)) {
				Stop(CameraWriteStop::ExternalWrite);
				return false;
			}
			// A sealed publication precedes the identity search above.
			if (sealed)
				return false;
			outstanding_.fetch_add(1);
			if (Find(destination)) {
				Stop(CameraWriteStop::ExternalWrite);
				EndWrite();
				return false;
			}
			return true;
		}

		void EndWrite() noexcept { outstanding_.fetch_sub(1); }
		[[nodiscard]] CameraWriteStop Reason() const noexcept { return stopped_.load(std::memory_order_acquire); }

	private:
		struct Identity
		{
			std::atomic<const void*> identity{};
			std::atomic_bool ready{};
		};

		Identity* Find(const void* candidate) noexcept
		{
			for (auto& entry : entries_) {
				const auto identity = entry.identity.load();
				if (identity == candidate)
					return &entry;
				if (!identity)
					break;
			}
			return nullptr;
		}

		void Stop(CameraWriteStop reason) noexcept
		{
			auto expected = CameraWriteStop::None;
			(void)stopped_.compare_exchange_strong(expected, reason, std::memory_order_acq_rel);
		}

		std::array<Identity, 4> entries_{};
		std::atomic_size_t outstanding_{};
		std::atomic_bool sealed_{};
		std::atomic<CameraWriteStop> stopped_{};
		std::mutex enrollment_;
	};
}
