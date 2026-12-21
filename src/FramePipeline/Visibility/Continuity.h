#pragma once

#include "UtilityVisibility.h"

namespace FramePipeline::Visibility
{
	struct CutAuthority
	{
		// Must check the same continuously held submission guard, native route and draw inputs.
		bool (*current)(void*, const ViewStamp&) noexcept{};
		void* scope{};
	};

	// An immediate cut within one stack-held DrawGuard. Never store in a frame or page cache.
	class Cut
	{
	public:
		Cut() = default;
		Cut(const Cut&) = delete;
		Cut& operator=(const Cut&) = delete;

		[[nodiscard]] bool Open(const DrawEvidence&, CutAuthority) noexcept;
		[[nodiscard]] bool Publish(const PyramidReceipt&) noexcept;
		[[nodiscard]] Dispatch Take(const DrawEvidence&, Cookie effectiveT3, Word requested) noexcept;
		[[nodiscard]] bool Current(const ViewStamp&) const noexcept;
		void Close() noexcept;

	private:
		enum class State { Empty, Open, Published, Taken, Closed };
		State state_{ State::Empty };
		DrawEvidence draw_{};
		CutAuthority owner_{};
		PyramidReceipt receipt_{};
	};

	struct IntervalStamp
	{
		Cookie canonicalDepthResource{};
		Word subresource{};
		std::uint64_t providerGeneration{}, fenceEpoch{}, checkedThroughOrdinal{};
		bool complete{};
	};

	// CPU-only gate for a future gap-free target writer provider. Each uncertain dispatch, target
	// mutation, loss of a route or ordering break must advance fenceEpoch or revoke complete.
	// No known current renderer provider supplies a complete IntervalStamp.
	class Continuity
	{
	public:
		[[nodiscard]] bool Open(const PyramidReceipt&, const IntervalStamp&, Word maxConsumers) noexcept;
		[[nodiscard]] Dispatch Take(const DrawEvidence&, const IntervalStamp&, Cookie effectiveT3, Word requested) noexcept;
		void Close() noexcept;

	private:
		PyramidReceipt receipt_{};
		IntervalStamp start_{};
		std::uint64_t lastConsumer_{};
		Word remaining_{};
	};
}
