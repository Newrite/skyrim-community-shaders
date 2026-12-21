#pragma once

#include "ReceiptReuse.h"
#include "FramePipeline/Publication.h"

#include <bitset>

namespace FramePipeline::Lighting::Child
{
	struct LaneStatus
	{
		Serial entered{}, sealed{}, ready{}, late{}, noSlot{}, invalidated{}, captureDrops{};
		Serial captured{}, prepared{}, ambiguous{}, tableDrops{}, invalidPose{};
		Serial matchedSetup{}, confirmed{}, movedOrdinal{}, proofMiss{}, reuseDenied{}, observedRuns{};
		Serial lastFrame{}, lastDigest{}, lastReadyFrame{}, lastQueueNs{}, lastWorkerNs{}, lastLeadNs{};
	};

	struct Status
	{
		const char* state{};
		std::array<LaneStatus, 2> lanes;
	};

	[[nodiscard]] Status ReadStatus() noexcept;

	struct LaneCounters
	{
		std::atomic<Serial> entered{}, sealed{}, ready{}, late{}, noSlot{}, invalidated{}, captureDrops{};
		std::atomic<Serial> captured{}, prepared{}, ambiguous{}, tableDrops{}, invalidPose{};
		std::atomic<Serial> matchedSetup{}, confirmed{}, movedOrdinal{}, proofMiss{}, reuseDenied{}, observedRuns{};
		std::atomic<Serial> lastFrame{}, lastDigest{}, lastReadyFrame{}, lastQueueNs{}, lastWorkerNs{}, lastLeadNs{};

		[[nodiscard]] LaneStatus Read() const noexcept
		{
			return { entered.load(), sealed.load(), ready.load(), late.load(), noSlot.load(), invalidated.load(), captureDrops.load(),
				captured.load(), prepared.load(), ambiguous.load(), tableDrops.load(), invalidPose.load(), matchedSetup.load(),
				confirmed.load(), movedOrdinal.load(), proofMiss.load(), reuseDenied.load(), observedRuns.load(),
				lastFrame.load(), lastDigest.load(), lastReadyFrame.load(), lastQueueNs.load(), lastWorkerNs.load(), lastLeadNs.load() };
		}
	};

	inline std::array<LaneCounters, 2> counts;

	// Only the presenting owner uses these leases, this scratch and the counter
	// update paths. The worker processes an address-free Snapshot into a Plan.
	class Schedule
	{
		using Exchange = Publication<Snapshot, Plan, Prepare>;
		struct DrawCounts
		{
			Word captured{}, matchedSetup{}, confirmed{}, movedOrdinal{}, proofMiss{}, reuseDenied{}, observedRuns{};
		} draws;

		Exchange queue;
		Exchange::WriteLease writer;
		Exchange::ReadLease reader;
		std::bitset<kCapacity> matched;
		SceneGeneration stamp;
		Material lastMaterial;
		Word lane{}, seen{}, lastOrdinal{};
		Serial digest{};
		bool usable{}, active{};

		void LoseLane() noexcept
		{
			if (active)
				counts[lane].invalidated.fetch_add(1, std::memory_order_relaxed);
			writer.Cancel();
			reader.Reset();
			active = false;
		}

	public:
		static constexpr Serial kMaxPhysicalFrame = (Exchange::kMaxFrame - 3) / 2;

		[[nodiscard]] bool Start() noexcept { return queue.Start(); }
		void Stop() noexcept { LoseLane(); queue.Stop(); }

		void BeginWorld(SceneGeneration live, bool invalidate) noexcept
		{
			LoseLane();
			stamp = live;
			seen = 0;
			usable = ValidStamp(live) && live.frame <= kMaxPhysicalFrame;
			if (usable && invalidate)
				queue.CancelBefore(Ticket(live.frame, 0));
		}

		void InvalidateWorld() noexcept
		{
			LoseLane();
			if (usable)
				queue.CancelBefore(Ticket(stamp.frame + 1, 0));
			usable = false;
		}

		[[nodiscard]] bool Begin(Word child) noexcept
		{
			if (!usable || child >= counts.size())
				return false;
			const Word bit = 1u << child;
			if (active || (seen & bit) || (child == 0 && seen)) {
				InvalidateWorld();
				return false;
			}
			seen |= bit;
			lane = child;
			lastOrdinal = 0;
			digest = 0;
			draws = {};
			matched.reset();
			auto& count = counts[lane];
			count.entered.fetch_add(1, std::memory_order_relaxed);
			reader = queue.TryAcquire(Ticket(stamp.frame - 1, lane));
			if (reader && !reader.OutputData().Current(stamp, lane))
				reader.Reset();
			if (reader) {
				const auto& plan = reader.OutputData();
				count.ready.fetch_add(1, std::memory_order_relaxed);
				count.prepared.fetch_add(plan.count, std::memory_order_relaxed);
				count.ambiguous.fetch_add(plan.ambiguous, std::memory_order_relaxed);
				count.tableDrops.fetch_add(plan.dropped, std::memory_order_relaxed);
				count.invalidPose.fetch_add(plan.invalidPose, std::memory_order_relaxed);
				const auto observed = Now();
				count.lastQueueNs.store(plan.preparedAt - plan.sealedAt, std::memory_order_relaxed);
				count.lastWorkerNs.store(plan.finishedAt - plan.preparedAt, std::memory_order_relaxed);
				count.lastLeadNs.store(observed - plan.finishedAt, std::memory_order_relaxed);
				count.lastReadyFrame.store(stamp.frame, std::memory_order_relaxed);
			} else {
				count.late.fetch_add(1, std::memory_order_relaxed);
			}
			writer = queue.BeginWrite(Ticket(stamp.frame, lane));
			if (!writer) {
				count.noSlot.fetch_add(1, std::memory_order_relaxed);
				reader.Reset();
				return false;
			}
			writer.InputData().Begin(stamp, lane);
			active = true;
			return true;
		}

		[[nodiscard]] bool Active() const noexcept { return active; }
		[[nodiscard]] bool Full() const noexcept { return active && writer.InputData().count == kCapacity; }

		void Overflow() noexcept
		{
			if (active)
				counts[lane].captureDrops.fetch_add(1, std::memory_order_relaxed);
			LoseLane();
		}

		[[nodiscard]] const PreparedRow* Before(Key key, const Pose& pose, const Material& scalar, Word stride, Word indices) noexcept
		{
			const auto* earlier = active && reader ? reader.OutputData().Find(key) : nullptr;
			if (!earlier || earlier->candidate.pose != pose || !earlier->candidate.material.SameSource(scalar) ||
				earlier->candidate.mesh.stride != stride || earlier->candidate.mesh.indexCount != indices)
				return nullptr;
			++draws.matchedSetup;
			return earlier;
		}

		void Record(const RigidRow& row, const PreparedRow* earlier, LeanCounts* lean) noexcept
		{
			if (!active)
				return;
			if (!writer.InputData().Append(row)) {
				Overflow();
				return;
			}
			++draws.captured;
			if (!earlier)
				return;
			// Setup, indexed draw and this ordered commit all run within the
			// same live lane and hold the read lease throughout.
			if (!ExactReceipt(*earlier, row, lean)) {
				++draws.proofMiss;
				return;
			}
			const auto index = static_cast<std::size_t>(earlier - reader.OutputData().rows.data());
			if (matched[index]) {
				++draws.reuseDenied;
				return;
			}
			matched.set(index);
			++draws.confirmed;
			if (row.ordinal != earlier->candidate.ordinal)
				++draws.movedOrdinal;
			if (!lastOrdinal || row.ordinal != lastOrdinal + 1 || lastMaterial != row.material)
				++draws.observedRuns;
			lastOrdinal = row.ordinal;
			lastMaterial = row.material;
			// A data-use receipt, not an authorization or full byte parity test.
			digest = std::rotl(digest, 7) ^ (static_cast<Serial>(row.ordinal) << 32 | earlier->world[3]);
			digest = std::rotl(digest, 7) ^ (static_cast<Serial>(earlier->world[7]) << 32 | earlier->world[23]);
		}

		void End() noexcept
		{
			if (!active)
				return;
			auto& count = counts[lane];
			writer.InputData().sealedAt = Now();
			if (writer.InputData().count && writer.Commit())
				count.sealed.fetch_add(1, std::memory_order_relaxed);
			writer.Cancel();
			reader.Reset();
			active = false;
			count.captured.fetch_add(draws.captured, std::memory_order_relaxed);
			count.matchedSetup.fetch_add(draws.matchedSetup, std::memory_order_relaxed);
			count.confirmed.fetch_add(draws.confirmed, std::memory_order_relaxed);
			count.movedOrdinal.fetch_add(draws.movedOrdinal, std::memory_order_relaxed);
			count.proofMiss.fetch_add(draws.proofMiss, std::memory_order_relaxed);
			count.reuseDenied.fetch_add(draws.reuseDenied, std::memory_order_relaxed);
			count.observedRuns.fetch_add(draws.observedRuns, std::memory_order_relaxed);
			count.lastDigest.store(digest, std::memory_order_relaxed);
			count.lastFrame.store(stamp.frame, std::memory_order_relaxed);
		}
	};
}
