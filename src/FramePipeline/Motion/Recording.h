#pragma once

#include "Sample.h"

#include <atomic>
#include <vector>

namespace FramePipeline::Motion
{
	struct Counter
	{
		const char* name;
		Serial Counts::* value;
	};

#define MOTION_COUNTER(name) Counter{ #name, &Counts::name }
	inline constexpr std::array counters{
		MOTION_COUNTER(frames), MOTION_COUNTER(depth), MOTION_COUNTER(sealed), MOTION_COUNTER(busy),
		MOTION_COUNTER(drawEntries), MOTION_COUNTER(records), MOTION_COUNTER(rejected), MOTION_COUNTER(scanned),
		MOTION_COUNTER(guarded), MOTION_COUNTER(authority), MOTION_COUNTER(missingSource), MOTION_COUNTER(filteredSource), MOTION_COUNTER(unprovedSource), MOTION_COUNTER(badSource),
		MOTION_COUNTER(badLayout), MOTION_COUNTER(unavailable), MOTION_COUNTER(appended), MOTION_COUNTER(workerHit),
		MOTION_COUNTER(workerMiss), MOTION_COUNTER(planned), MOTION_COUNTER(grouped), MOTION_COUNTER(collisions),
		MOTION_COUNTER(stale), MOTION_COUNTER(full), MOTION_COUNTER(saturated), MOTION_COUNTER(absent),
		MOTION_COUNTER(changedWorld), MOTION_COUNTER(matched), MOTION_COUNTER(pageCalls), MOTION_COUNTER(dispatched),
		MOTION_COUNTER(uploadedBytes), MOTION_COUNTER(rebased), MOTION_COUNTER(noCull), MOTION_COUNTER(side),
		MOTION_COUNTER(hiz), MOTION_COUNTER(pyramidBuilds), MOTION_COUNTER(pyramidSkips), MOTION_COUNTER(admissionDrops),
		MOTION_COUNTER(proofMiss), MOTION_COUNTER(projectedCrops), MOTION_COUNTER(fallbackCrops),
		MOTION_COUNTER(hizDeferredOwners), MOTION_COUNTER(hizNoAttemptScopes), MOTION_COUNTER(pyramidCopies), MOTION_COUNTER(pyramidDispatches),
		MOTION_COUNTER(visibilityResource), MOTION_COUNTER(visibilityViewport), MOTION_COUNTER(visibilitySamples),
		MOTION_COUNTER(depthClipOff), MOTION_COUNTER(depthBias), MOTION_COUNTER(slopeBias), MOTION_COUNTER(biasClamp),
		MOTION_COUNTER(unsupportedDepthBias),
		MOTION_COUNTER(privatePairs), MOTION_COUNTER(passed), MOTION_COUNTER(noCoverage),
		MOTION_COUNTER(changedPixels), MOTION_COUNTER(differentPixels), MOTION_COUNTER(draws), MOTION_COUNTER(original),
		MOTION_COUNTER(restoreFailures), MOTION_COUNTER(terminalSkipped), MOTION_COUNTER(pageFailed), MOTION_COUNTER(late),
		MOTION_COUNTER(earlySlots), MOTION_COUNTER(confirmed), MOTION_COUNTER(earlyWorld), MOTION_COUNTER(cpuCaptureTicks),
		MOTION_COUNTER(cpuDispatchTicks), MOTION_COUNTER(cpuSubmitTicks), MOTION_COUNTER(cpuPublishTicks),
		MOTION_COUNTER(waitingForMesh), MOTION_COUNTER(warmAdmissions), MOTION_COUNTER(workerQueueDrops),
		MOTION_COUNTER(asyncRequests), MOTION_COUNTER(seekWraps), MOTION_COUNTER(hoistDispatch), MOTION_COUNTER(hoistPrepared),
		MOTION_COUNTER(hoistDraws), MOTION_COUNTER(argumentCopies), MOTION_COUNTER(argumentSkips), MOTION_COUNTER(argumentResults),
		MOTION_COUNTER(plannedOwners), MOTION_COUNTER(residentOwners), MOTION_COUNTER(retainedOwners),
		MOTION_COUNTER(plannedIndices), MOTION_COUNTER(residentIndices), MOTION_COUNTER(retainedIndices),
		MOTION_COUNTER(packetsChecked), MOTION_COUNTER(focusesCulled), MOTION_COUNTER(referenceDraws),
		MOTION_COUNTER(confirmedPackets), MOTION_COUNTER(packetIndices),
		MOTION_COUNTER(suffixReceipts), MOTION_COUNTER(suffixEvents), MOTION_COUNTER(suffixIssued),
		MOTION_COUNTER(suffixIssuedIndices), MOTION_COUNTER(suffixAmbiguous), MOTION_COUNTER(suffixRepeated),
		MOTION_COUNTER(suffixOwners), MOTION_COUNTER(suffixIndices),
		MOTION_COUNTER(suffixZeroedOwners), MOTION_COUNTER(suffixZeroedIndices)
	};
#undef MOTION_COUNTER
	static_assert(counters.size() * sizeof(Serial) == sizeof(Counts));

	enum class Reason : Word { None, Requested, Duration, Capacity };
	enum class Phase : Word { Open, Writing, Finalizing, Stopped };

	struct Row
	{
		Sample sample;
		Serial trial{};
		bool deltaValid{};
		std::array<Serial, counters.size()> delta{};
	};

	/** @brief Preallocated single writer and nonblocking stop requests. Stopped rows are immutable. */
	class Recording
	{
	public:
		Recording(Serial identity, Serial begin, Serial hz, Word seconds, Word capacity) :
			id(identity), start(begin), frequency(hz), duration(seconds), limit(capacity), rows(capacity)
		{}

		const Serial id, start, frequency;
		const Word duration, limit;

		[[nodiscard]] Word Count() const noexcept { return size.load(std::memory_order_acquire); }
		[[nodiscard]] Serial Rejected() const noexcept { return rejected.load(std::memory_order_relaxed); }
		[[nodiscard]] bool Stopped() const noexcept { return phase.load(std::memory_order_acquire) == Phase::Stopped; }
		[[nodiscard]] Reason StopReason() const noexcept { return reason.load(std::memory_order_acquire); }
		[[nodiscard]] Serial End() const noexcept { return Stopped() ? ended : 0; }
		[[nodiscard]] const Row& Read(Word index) const noexcept { return rows[index]; }

		void Stop(Reason why, Serial now) noexcept
		{
			Mark(why);
			Finalize(now);
		}

		void Refresh(Serial now) noexcept
		{
			if (Elapsed(now))
				Mark(Reason::Duration);
			if (StopReason() != Reason::None)
				Finalize(now);
		}

		void Append(const Sample& current, Serial trial, const Counts* counts) noexcept
		{
			auto open = Phase::Open;
			if (!phase.compare_exchange_strong(open, Phase::Writing, std::memory_order_acquire))
				return;
			if (Elapsed(current.qpc))
				Mark(Reason::Duration);
			if (StopReason() == Reason::None) {
				if (current.qpc < start || !current.frame || current.qpc <= previousQpc || current.frame <= previousFrame) {
					rejected.fetch_add(1, std::memory_order_relaxed);
				} else {
					const auto index = size.load(std::memory_order_relaxed);
					auto& row = rows[index];
					row.sample = current;
					row.trial = trial;
					if (counts && trial && trial == previousTrial && current.scene == previousScene &&
					    current.frame - 1 == previousFrame) {
						row.deltaValid = true;
						for (std::size_t i = 0; i < counters.size(); ++i) {
							const auto member = counters[i].value;
							if (counts->*member < previous.*member) {
								row.deltaValid = false;
								break;
							}
							row.delta[i] = counts->*member - previous.*member;
						}
					}
					previousTrial = counts ? trial : 0;
					if (previousTrial)
						previous = *counts;
					previousScene = current.scene;
					previousQpc = current.qpc;
					previousFrame = current.frame;
					size.store(index + 1, std::memory_order_release);
					if (index + 1 == limit)
						Mark(Reason::Capacity);
				}
			}
			phase.store(Phase::Open, std::memory_order_release);
			if (StopReason() != Reason::None)
				Finalize(current.qpc);
		}

	private:
		[[nodiscard]] bool Elapsed(Serial qpc) const noexcept
		{
			return qpc >= start && qpc - start >= frequency * duration;
		}

		void Mark(Reason value) noexcept
		{
			auto none = Reason::None;
			(void)reason.compare_exchange_strong(none, value, std::memory_order_acq_rel);
		}

		void Finalize(Serial now) noexcept
		{
			auto open = Phase::Open;
			if (!phase.compare_exchange_strong(open, Phase::Finalizing, std::memory_order_acquire))
				return;
			ended = now >= previousQpc ? now : previousQpc;
			phase.store(Phase::Stopped, std::memory_order_release);
		}

		std::vector<Row> rows;
		std::atomic<Phase> phase{ Phase::Open };
		std::atomic<Reason> reason{ Reason::None };
		std::atomic<Word> size{};
		std::atomic<Serial> rejected{};
		Serial ended{}, previousQpc{}, previousFrame{}, previousScene{}, previousTrial{};
		Counts previous;
	};
}
