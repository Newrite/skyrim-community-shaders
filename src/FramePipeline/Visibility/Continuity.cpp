#include "Continuity.h"

namespace FramePipeline::Visibility
{
	namespace
	{
		Dispatch WithoutPyramid(const DrawEvidence& draw, Word requested) noexcept
		{
			return BuildDispatch(requested, draw);
		}
	}

	bool Cut::Open(const DrawEvidence& draw, CutAuthority owner) noexcept
	{
		BuildConstants params;
		if (state_ != State::Empty || !owner.current || !owner.scope || !draw.firstOrdinal ||
			BuildDispatch(Side, draw).status != OcclusionStatus::SideOnly ||
			!PreparePyramidPass(draw.stamp, draw.direction, 0, params) || !owner.current(owner.scope, draw.stamp))
			return false;
		draw_ = draw;
		draw_.monotoneDepth = true;
		owner_ = owner;
		state_ = State::Open;
		return true;
	}

	bool Cut::Publish(const PyramidReceipt& receipt) noexcept
	{
		if (state_ != State::Open)
			return false;
		if (!Current(receipt.stamp) || receipt.lastOccluderOrdinal != draw_.firstOrdinal - 1 ||
			BuildDispatch(HierarchicalDepth, draw_, &receipt, receipt.pyramidSRV).status != OcclusionStatus::Enabled) {
			Close();
			return false;
		}
		receipt_ = receipt;
		state_ = State::Published;
		return true;
	}

	Dispatch Cut::Take(const DrawEvidence& draw, Cookie effectiveT3, Word requested) noexcept
	{
		if (state_ != State::Published)
			return WithoutPyramid(draw, requested);
		if (!Current(draw.stamp) || draw.firstOrdinal != draw_.firstOrdinal ||
			draw.direction != draw_.direction || draw.format != draw_.format) {
			Close();
			return WithoutPyramid(draw, requested);
		}
		auto authorized = draw;
		authorized.monotoneDepth = true;
		const auto result = BuildDispatch(requested, authorized, &receipt_, effectiveT3);
		if (result.status == OcclusionStatus::Enabled)
			state_ = State::Taken;
		else
			Close();
		return result;
	}

	bool Cut::Current(const ViewStamp& stamp) const noexcept
	{
		return owner_.current && draw_.stamp == stamp && owner_.current(owner_.scope, stamp);
	}

	void Cut::Close() noexcept
	{
		state_ = State::Closed;
		owner_ = {};
		receipt_ = {};
	}

	bool Continuity::Open(const PyramidReceipt& receipt, const IntervalStamp& start, Word maxConsumers) noexcept
	{
		if (receipt_.published || !receipt.published || !receipt.physicalSamples || !receipt.producerSerial ||
			!start.complete || !start.canonicalDepthResource || !start.providerGeneration || !start.fenceEpoch ||
			start.checkedThroughOrdinal != receipt.lastOccluderOrdinal || !maxConsumers)
			return false;
		receipt_ = receipt;
		start_ = start;
		lastConsumer_ = start.checkedThroughOrdinal;
		remaining_ = maxConsumers;
		return true;
	}

	Dispatch Continuity::Take(const DrawEvidence& draw, const IntervalStamp& now, Cookie effectiveT3, Word requested) noexcept
	{
		if (!remaining_)
			return WithoutPyramid(draw, requested);
		if (!now.complete || now.canonicalDepthResource != start_.canonicalDepthResource || now.subresource != start_.subresource ||
			now.providerGeneration != start_.providerGeneration || now.fenceEpoch != start_.fenceEpoch ||
			draw.firstOrdinal <= lastConsumer_ || now.checkedThroughOrdinal != draw.firstOrdinal - 1 || draw.stamp != receipt_.stamp) {
			Close();
			return WithoutPyramid(draw, requested);
		}
		auto authorized = draw;
		authorized.monotoneDepth = true;
		const auto result = BuildDispatch(requested, authorized, &receipt_, effectiveT3);
		if (result.status == OcclusionStatus::Enabled) {
			lastConsumer_ = draw.firstOrdinal;
			--remaining_;
		} else {
			Close();
		}
		return result;
	}

	void Continuity::Close() noexcept
	{
		receipt_ = {};
		start_ = {};
		lastConsumer_ = 0;
		remaining_ = 0;
	}
}
