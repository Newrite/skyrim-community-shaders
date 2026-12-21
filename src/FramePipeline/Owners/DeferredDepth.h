#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace FramePipeline::Owners
{
	// Intern this equality only after verifying the live context, immutable
	// page, true depth epoch, output/raster state and actual query ownership.
	struct DepthRunKey
	{
		std::uint64_t scope{}, packet{}, bindings{};
		bool operator==(const DepthRunKey&) const = default;
	};

	struct DepthMember
	{
		std::uint64_t replay{};
		std::uint32_t ordinal{}, lane{};
	};

	enum class BatchIssue
	{
		Rejected, Issued, Fault
	};

	enum class DepthAction
	{
		NativeNow, Deferred, Fault
	};

	// The owner starts a run only under a continuous barrier authority. Each
	// accepted member separately leases a prepared, stock-equivalent replay.
	// On Fault commands may already have executed. Do not retry them.
	struct DepthSink
	{
		using Batch = BatchIssue (*)(void*, DepthRunKey, std::span<const DepthMember>) noexcept;
		using Replay = bool (*)(void*, DepthRunKey, DepthMember) noexcept;
		void* state{};
		Batch batch{};
		Replay replay{};
	};

	/** @brief Keep actual prepared members for one complete ordered packet. */
	class DeferredDepth
	{
	public:
		static constexpr std::size_t Capacity = 32;
		DeferredDepth() = default;
		DeferredDepth(const DeferredDepth&) = delete;
		DeferredDepth& operator=(const DeferredDepth&) = delete;

		/** @brief Owners must empty the run before closing its context or replay lease. */
		[[nodiscard]] bool Pending() const noexcept { return active && count; }
		[[nodiscard]] bool Faulted() const noexcept { return faulted; }

		/** @brief Claim a finite packet under an explicit active barrier and replay owner. */
		[[nodiscard]] bool Arm(DepthRunKey key, std::uint32_t expected, DepthSink operations) noexcept
		{
			if (active || flushing || faulted || !key.scope || !key.packet || !key.bindings ||
			    expected < 2 || expected > Capacity || !operations.batch || !operations.replay)
				return false;
			run = key;
			size = expected;
			sink = operations;
			active = true;
			return true;
		}

		/** @brief Call only for the current actual DrawIndexed after all original preparations. */
		[[nodiscard]] DepthAction Accept(DepthRunKey key, DepthMember member) noexcept
		{
			if (flushing)
				faulted = true;
			if (faulted)
				return DepthAction::Fault;
			if (!active)
				return DepthAction::NativeNow;
			if (key != run || !member.replay || !member.ordinal || member.lane != count ||
			    (count && (member.ordinal <= members[count - 1].ordinal ||
			               member.ordinal - members[count - 1].ordinal != 1)))
				return Barrier() ? DepthAction::NativeNow : DepthAction::Fault;

			members[count++] = member;
			if (count < size)
				return DepthAction::Deferred;
			return Barrier() ? DepthAction::Deferred : DepthAction::Fault;
		}

		/** @brief Resolve queued commands before forwarding an observable boundary. */
		[[nodiscard]] bool Barrier() noexcept
		{
			if (flushing)
				faulted = true;
			if (faulted)
				return false;
			if (!active)
				return true;
			active = false;
			flushing = true;
			const auto issue = count == size ?
				sink.batch(sink.state, run, std::span<const DepthMember>(members.data(), count)) :
				BatchIssue::Rejected;
			bool restored = issue != BatchIssue::Fault;
			if (issue == BatchIssue::Rejected && !faulted) {
				for (std::size_t i = 0; i < count; ++i) {
					if (!sink.replay(sink.state, run, members[i]) || faulted) {
						restored = false;
						break;
					}
				}
			}
			count = size = 0;
			flushing = false;
			faulted = faulted || !restored;
			return !faulted;
		}

	private:
		std::array<DepthMember, Capacity> members{};
		DepthRunKey run{};
		DepthSink sink{};
		std::size_t count{}, size{};
		bool active{}, flushing{}, faulted{};
	};
}
