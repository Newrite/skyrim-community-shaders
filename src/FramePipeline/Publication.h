#pragma once

#include <array>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <thread>
#include <type_traits>
#include <utility>

namespace FramePipeline
{
	/** Single-owner exchange with one CPU worker. Start and stop are lifecycle operations. */
	template <class Input, class Output, class Prepare>
	class Publication
	{
	public:
		using Frame = std::uint64_t;
		static constexpr std::size_t kSlots = 3;
		static constexpr Frame kMaxFrame = (std::numeric_limits<Frame>::max)() >> 3;

		struct Statistics
		{
			std::uint64_t published{}, acquired{}, missed{}, noSlot{};
			std::uint64_t prepared{}, failed{}, abandoned{};
		};

	private:
		static_assert(std::atomic<Frame>::is_always_lock_free);
		static_assert(std::is_nothrow_invocable_r_v<bool, Prepare&, const Input&, Output&, const std::atomic_bool&>,
			"Prepare must return success and accept a per-request cancellation flag without throwing");

		enum class Phase : Frame { Free, Writing, Ready, Running, Complete, Reading };

		static constexpr Frame Tag(Frame frame, Phase phase) noexcept
		{
			return (frame << 3) | static_cast<Frame>(phase);
		}

		static constexpr Frame FrameOf(Frame tag) noexcept { return tag >> 3; }
		static constexpr Phase PhaseOf(Frame tag) noexcept { return static_cast<Phase>(tag & 7); }

		struct Slot
		{
			std::atomic<Frame> tag{};
			std::atomic_bool cancelled{};
			Input input{};
			Output output{};
		};

		struct State
		{
			explicit State(Prepare a_prepare) : prepare(std::move(a_prepare)) {}

			void Wake() noexcept
			{
				wake.fetch_add(1, std::memory_order_release);
				wake.notify_one();
			}

			[[nodiscard]] bool Stale(const Slot& slot, Frame frame) const noexcept
			{
				return stopping.load(std::memory_order_acquire) ||
					slot.cancelled.load(std::memory_order_acquire) ||
					frame < firstWanted.load(std::memory_order_acquire);
			}

			std::array<Slot, kSlots> slots;
			Prepare prepare;
			std::atomic<Frame> firstWanted{};
			std::atomic<Frame> wake{};
			std::atomic_bool stopping{ true };
			std::atomic_uint64_t published{}, acquired{}, missed{}, noSlot{};
			std::atomic_uint64_t prepared{}, failed{}, abandoned{};
		};

		static bool Reclaim(Slot& slot, Frame tag) noexcept
		{
			return slot.tag.compare_exchange_strong(tag, 0, std::memory_order_acq_rel, std::memory_order_acquire);
		}

	public:
		/** A private preallocated input slot. The reference is valid only until commit or cancel. */
		class WriteLease
		{
		public:
			WriteLease() = default;
			WriteLease(const WriteLease&) = delete;
			WriteLease& operator=(const WriteLease&) = delete;
			WriteLease(WriteLease&& other) noexcept :
				state(std::move(other.state)), slot(other.slot), frame(other.frame)
			{}

			WriteLease& operator=(WriteLease&& other) noexcept
			{
				if (this != &other) {
					Cancel();
					state = std::move(other.state);
					slot = other.slot;
					frame = other.frame;
				}
				return *this;
			}

			~WriteLease() { Cancel(); }

			explicit operator bool() const noexcept { return static_cast<bool>(state); }
			[[nodiscard]] Frame FrameId() const noexcept { return frame; }

			/** Initialize every input field the worker will read for this frame. */
			[[nodiscard]] Input& InputData() const noexcept
			{
				assert(state);
				return state->slots[slot].input;
			}

			/** Publish the immutable input. The lease is consumed even if the frame has expired. */
			[[nodiscard]] bool Commit() noexcept
			{
				if (!state)
					return false;
				auto owner = std::move(state);
				auto& entry = owner->slots[slot];
				if (owner->Stale(entry, frame)) {
					entry.tag.store(0, std::memory_order_release);
					return false;
				}
				entry.tag.store(Tag(frame, Phase::Ready), std::memory_order_release);
				owner->published.fetch_add(1, std::memory_order_relaxed);
				owner->Wake();
				return true;
			}

			/** Recycle the private slot without queuing work. */
			void Cancel() noexcept
			{
				if (state) {
					state->slots[slot].tag.store(0, std::memory_order_release);
					state.reset();
				}
			}

		private:
			friend class Publication;
			WriteLease(const std::shared_ptr<State>& a_state, std::size_t a_slot, Frame a_frame) noexcept :
				state(a_state), slot(a_slot), frame(a_frame)
			{}
			std::shared_ptr<State> state;
			std::size_t slot{};
			Frame frame{};
		};

		/** Pins a completed output until release. A held output survives Stop. */
		class ReadLease
		{
		public:
			ReadLease() = default;
			ReadLease(const ReadLease&) = delete;
			ReadLease& operator=(const ReadLease&) = delete;
			ReadLease(ReadLease&& other) noexcept :
				state(std::move(other.state)), slot(other.slot), frame(other.frame)
			{}

			ReadLease& operator=(ReadLease&& other) noexcept
			{
				if (this != &other) {
					Reset();
					state = std::move(other.state);
					slot = other.slot;
					frame = other.frame;
				}
				return *this;
			}

			~ReadLease() { Reset(); }

			explicit operator bool() const noexcept { return static_cast<bool>(state); }
			[[nodiscard]] Frame FrameId() const noexcept { return frame; }

			/** Read-only result. Keep the lease alive while using this reference. */
			[[nodiscard]] const Output& OutputData() const noexcept
			{
				assert(state);
				return state->slots[slot].output;
			}

			/** Release the CPU slot. GPU resource retirement belongs to the consumer. */
			void Reset() noexcept
			{
				if (state) {
					state->slots[slot].tag.store(0, std::memory_order_release);
					state.reset();
				}
			}

		private:
			friend class Publication;
			ReadLease(const std::shared_ptr<State>& a_state, std::size_t a_slot, Frame a_frame) noexcept :
				state(a_state), slot(a_slot), frame(a_frame)
			{}
			std::shared_ptr<State> state;
			std::size_t slot{};
			Frame frame{};
		};

		/** Construct and allocate all slot storage outside the frame loop. */
		explicit Publication(Prepare prepare = {}) : state(std::make_shared<State>(std::move(prepare))) {}
		Publication(const Publication&) = delete;
		Publication& operator=(const Publication&) = delete;
		~Publication() { Stop(); }

		/** Start the worker. Restart requires all previous leases to have been released. */
		[[nodiscard]] bool Start() noexcept
		{
			if (worker.joinable())
				return false;
			for (const auto& slot : state->slots)
				if (slot.tag.load(std::memory_order_acquire) != 0)
					return false;
			hasBegun = false;
			state->firstWanted.store(0, std::memory_order_relaxed);
			state->stopping.store(false, std::memory_order_release);
			try {
				worker = std::thread([owner = state] { Run(*owner); });
				return true;
			} catch (...) {
				state->stopping.store(true, std::memory_order_release);
				return false;
			}
		}

		/** Cancel outstanding work and join the worker outside the frame loop. */
		void Stop() noexcept
		{
			if (!worker.joinable())
				return;
			state->stopping.store(true, std::memory_order_release);
			for (auto& slot : state->slots)
				slot.cancelled.store(true, std::memory_order_release);
			state->Wake();
			worker.join();
			for (auto& slot : state->slots) {
				const auto tag = slot.tag.load(std::memory_order_relaxed);
				if (PhaseOf(tag) == Phase::Ready || PhaseOf(tag) == Phase::Complete)
					slot.tag.store(0, std::memory_order_release);
			}
		}

		/** Reserve a private slot for a strictly increasing frame ID. Never waits for a slot. */
		[[nodiscard]] WriteLease BeginWrite(Frame frame) noexcept
		{
			if (frame > kMaxFrame || (hasBegun && frame <= latestBegun) ||
				state->stopping.load(std::memory_order_acquire) ||
				frame < state->firstWanted.load(std::memory_order_acquire))
				return {};
			for (std::size_t i = 0; i < kSlots; ++i) {
				auto& slot = state->slots[i];
				Frame empty{};
				if (slot.tag.compare_exchange_strong(empty, Tag(frame, Phase::Writing),
						std::memory_order_acquire, std::memory_order_relaxed)) {
					slot.cancelled.store(false, std::memory_order_relaxed);
					hasBegun = true;
					latestBegun = frame;
					return WriteLease(state, i, frame);
				}
			}
			state->noSlot.fetch_add(1, std::memory_order_relaxed);
			return {};
		}

		/** Fill and publish a private slot in one owner call. */
		template <class Fill>
		[[nodiscard]] bool TryPublish(Frame frame, Fill&& fill) noexcept(std::is_nothrow_invocable_v<Fill&&, Input&>)
		{
			auto lease = BeginWrite(frame);
			if (!lease)
				return false;
			std::invoke(std::forward<Fill>(fill), lease.InputData());
			return lease.Commit();
		}

		/** Discard older queued/results and signal older running jobs. Keeps held leases valid. */
		void CancelBefore(Frame firstFrameToKeep) noexcept
		{
			if (firstFrameToKeep <= state->firstWanted.load(std::memory_order_relaxed))
				return;
			state->firstWanted.store(firstFrameToKeep, std::memory_order_seq_cst);
			for (auto& slot : state->slots) {
				auto tag = slot.tag.load(std::memory_order_seq_cst);
				if (!tag || FrameOf(tag) >= firstFrameToKeep)
					continue;
				const auto phase = PhaseOf(tag);
				if (phase == Phase::Ready || phase == Phase::Complete) {
					if (slot.tag.compare_exchange_strong(tag, 0, std::memory_order_seq_cst))
						continue;
					// The worker may have claimed and completed the same frame in the meantime.
					if (PhaseOf(tag) == Phase::Complete && Reclaim(slot, tag))
						continue;
				}
				if (PhaseOf(tag) == Phase::Running || PhaseOf(tag) == Phase::Writing)
					slot.cancelled.store(true, std::memory_order_release);
			}
		}

		/** Try the exact frame once. Requests also expire older work. */
		[[nodiscard]] ReadLease TryAcquire(Frame exactFrame) noexcept
		{
			if (exactFrame <= kMaxFrame && !state->stopping.load(std::memory_order_acquire) &&
				exactFrame >= state->firstWanted.load(std::memory_order_acquire)) {
				CancelBefore(exactFrame);
				for (std::size_t i = 0; i < kSlots; ++i) {
					auto expected = Tag(exactFrame, Phase::Complete);
					if (state->slots[i].tag.compare_exchange_strong(expected, Tag(exactFrame, Phase::Reading),
							std::memory_order_acquire, std::memory_order_relaxed)) {
						state->acquired.fetch_add(1, std::memory_order_relaxed);
						return ReadLease(state, i, exactFrame);
					}
				}
			}
			state->missed.fetch_add(1, std::memory_order_relaxed);
			return {};
		}

		/** Cumulative observations. A concurrent worker update may fall between field reads. */
		[[nodiscard]] Statistics GetStatistics() const noexcept
		{
			return { state->published.load(std::memory_order_relaxed), state->acquired.load(std::memory_order_relaxed),
				state->missed.load(std::memory_order_relaxed), state->noSlot.load(std::memory_order_relaxed),
				state->prepared.load(std::memory_order_relaxed), state->failed.load(std::memory_order_relaxed),
				state->abandoned.load(std::memory_order_relaxed) };
		}

	private:
		struct Pending
		{
			Slot* slot{};
			Frame tag{};
		};

		static Pending Newest(State& state) noexcept
		{
			Pending pending;
			for (auto& slot : state.slots) {
				const auto tag = slot.tag.load(std::memory_order_acquire);
				if (PhaseOf(tag) == Phase::Ready && tag > pending.tag)
					pending = { &slot, tag };
			}
			return pending;
		}

		static void Process(State& state, Slot& slot, Frame frame) noexcept
		{
			if (state.Stale(slot, frame)) {
				state.abandoned.fetch_add(1, std::memory_order_relaxed);
				slot.tag.store(0, std::memory_order_release);
				return;
			}
			const bool ready = state.prepare(std::as_const(slot.input), slot.output, std::as_const(slot.cancelled));
			if (state.Stale(slot, frame)) {
				state.abandoned.fetch_add(1, std::memory_order_relaxed);
				slot.tag.store(0, std::memory_order_release);
			} else if (!ready) {
				state.failed.fetch_add(1, std::memory_order_relaxed);
				slot.tag.store(0, std::memory_order_release);
			} else {
				state.prepared.fetch_add(1, std::memory_order_relaxed);
				const auto complete = Tag(frame, Phase::Complete);
				slot.tag.store(complete, std::memory_order_seq_cst);
				// The owner's ordered expiration sweep or this post-publication check sees the other.
				if (frame < state.firstWanted.load(std::memory_order_seq_cst))
					(void)Reclaim(slot, complete);
			}
		}

		static void Run(State& state) noexcept
		{
			while (!state.stopping.load(std::memory_order_acquire)) {
				const auto wake = state.wake.load(std::memory_order_acquire);
				auto pending = Newest(state);
				if (pending.slot) {
					const auto frame = FrameOf(pending.tag);
					if (pending.slot->tag.compare_exchange_strong(pending.tag, Tag(frame, Phase::Running),
							std::memory_order_acquire, std::memory_order_relaxed))
						Process(state, *pending.slot, frame);
				} else if (!state.stopping.load(std::memory_order_acquire)) {
					state.wake.wait(wake, std::memory_order_acquire);
				}
			}
		}

		std::shared_ptr<State> state;
		std::thread worker;
		Frame latestBegun{};
		bool hasBegun{};
	};
}
