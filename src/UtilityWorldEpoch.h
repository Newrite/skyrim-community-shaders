#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace UtilityWorldCapture
{
	// Each bucket is independent across renderer threads. Entries run before
	// D3D11 forwarding and exits after it. Zero is never a published receipt.
	class ResourceEpoch
	{
	public:
		struct Ticket
		{
			std::uint64_t before{}, during{};
		};

		[[nodiscard]] Ticket Begin() noexcept
		{
			auto old = state_.load(std::memory_order_acquire);
			for (;;) {
				if (old == kRevoked)
					return {};
				const auto generation = old >> kCountBits;
				const auto active = old & kCountMask;
				const bool exhausted = generation >= kLastGeneration || active == kCountMask;
				const auto next = exhausted ? kRevoked : old + kOneGeneration + 1;
				if (state_.compare_exchange_weak(old, next, std::memory_order_acq_rel, std::memory_order_acquire))
					return exhausted ? Ticket{} : Ticket{ generation, generation + 1 };
			}
		}

		[[nodiscard]] std::uint64_t End(Ticket ticket) noexcept
		{
			if (!ticket.during)
				return 0;
			auto old = state_.load(std::memory_order_acquire);
			for (;;) {
				if (old == kRevoked)
					return 0;
				const auto generation = old >> kCountBits;
				const auto active = old & kCountMask;
				const bool invalid = generation >= kLastGeneration || active == 0;
				const auto next = invalid ? kRevoked : old + kOneGeneration - 1;
				const bool clean = !invalid && active == 1 && generation == ticket.during;
				if (state_.compare_exchange_weak(old, next, std::memory_order_acq_rel, std::memory_order_acquire))
					return clean ? generation + 1 : 0;
			}
		}

		[[nodiscard]] bool Current(std::uint64_t generation) const noexcept
		{
			return generation && generation <= kLastGeneration &&
				state_.load(std::memory_order_acquire) == (generation << kCountBits);
		}

	private:
		static constexpr unsigned kCountBits = 16;
		static constexpr std::uint64_t kOneGeneration = std::uint64_t{ 1 } << kCountBits;
		static constexpr std::uint64_t kCountMask = kOneGeneration - 1;
		static constexpr std::uint64_t kRevoked = (std::numeric_limits<std::uint64_t>::max)();
		static constexpr std::uint64_t kLastGeneration = (kRevoked >> kCountBits) - 1;
		std::atomic_uint64_t state_{};
	};

	// No reclamation or key reuse: even a resource which leaves the native pool
	// remains observable for the rest of the process.
	class ResourceLedger
	{
		struct Slot
		{
			std::atomic_uintptr_t key{};
			ResourceEpoch epoch;
		};

	public:
		// This borrows a process-lifetime ledger slot, not the D3D resource.
		// The actual writer still updates the same ResourceEpoch in that slot.
		class Borrow
		{
		public:
			Borrow() = default;
			[[nodiscard]] explicit operator bool() const noexcept { return slot_ != nullptr; }
			[[nodiscard]] bool Contains(const ResourceEpoch* epoch) const noexcept
			{
				return slot_ && &slot_->epoch == epoch;
			}
			[[nodiscard]] bool Current(std::uintptr_t resource, std::uint64_t generation) const noexcept
			{
				return slot_ && !ledger_->Revoked() &&
				       slot_->key.load(std::memory_order_acquire) == resource && slot_->epoch.Current(generation);
			}

		private:
			friend class ResourceLedger;
			Borrow(const ResourceLedger* ledger, const Slot* slot) noexcept : ledger_(ledger), slot_(slot) {}
			const ResourceLedger* ledger_{};
			const Slot* slot_{};
		};

		[[nodiscard]] Borrow FindBorrow(std::uintptr_t resource, bool enroll = false) noexcept
		{
			return Borrow(this, FindSlot(resource, enroll));
		}

		[[nodiscard]] ResourceEpoch* Find(std::uintptr_t resource, bool enroll = false) noexcept
		{
			auto* slot = FindSlot(resource, enroll);
			return slot ? &slot->epoch : nullptr;
		}

		void Revoke() noexcept { revoked_.store(true, std::memory_order_release); }
		[[nodiscard]] bool Revoked() const noexcept { return revoked_.load(std::memory_order_acquire); }

	private:
		[[nodiscard]] Slot* FindSlot(std::uintptr_t resource, bool enroll) noexcept
		{
			if (!resource || Revoked())
				return nullptr;
			const auto start = ((resource >> 4) ^ (resource >> 11) ^ (resource >> 19)) & (kSlots - 1);
			for (std::size_t offset = 0; offset < kSlots; ++offset) {
				auto& slot = slots_[(start + offset) & (kSlots - 1)];
				auto key = slot.key.load(std::memory_order_acquire);
				if (enroll && !key)
					slot.key.compare_exchange_strong(key, resource, std::memory_order_acq_rel);
				if (key == resource || (enroll && !key))
					return &slot;
				if (!key)
					return nullptr;
			}
			if (enroll)
				Revoke();
			return nullptr;
		}

		static constexpr std::size_t kSlots = 64;
		std::array<Slot, kSlots> slots_{};
		std::atomic_bool revoked_{};
	};

	[[nodiscard]] inline constexpr bool ValidMapAddress(std::uintptr_t mapped) noexcept
	{
		return mapped && mapped <= (std::numeric_limits<std::uintptr_t>::max)() - 79;
	}

	[[nodiscard]] inline constexpr bool IsWorldDestination(std::uintptr_t mapped, std::uintptr_t output) noexcept
	{
		return ValidMapAddress(mapped) && output == mapped + 16;
	}

	[[nodiscard]] inline constexpr bool DisjointStackSource(std::uintptr_t source, std::uintptr_t mapped,
		std::size_t mappedBytes) noexcept
	{
		return source && source <= (std::numeric_limits<std::uintptr_t>::max)() - 63 && mapped &&
			(source <= mapped ? mapped - source >= 64 : source - mapped >= mappedBytes);
	}
}
