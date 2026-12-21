#include "Runtime.h"

#include <utility>

namespace FramePipeline::Detail
{
	Hoist::PageOption Authority::HoistInput() const noexcept
	{
		if (!trial.Settings().hoist || !trial.reader)
			return {};
		const auto& plan = trial.reader.OutputData();
		return { &trial.resources->hoist,
			{ trial.ticket, camera, record.depthEpoch, binding.shaderEpoch, plan.size.instances, Hoist::Effect::Ordinary },
			binding.vs.Get() };
	}

	void Authority::InspectArguments(Word flags) noexcept
	{
		using namespace Visibility;
		if (!trial.Settings().readback || !trial.resources->arguments || trial.Settings().mode != Mode::Prepare)
			return;
		auto& totals = trial.output.totals;
		if (trial.pendingArguments) {
			++totals.argumentSkips;
			return;
		}
		auto& probe = *trial.resources->arguments;
		auto* buffer = trial.page ? trial.page->PreparedArguments(trial.ticket) :
		                            trial.alternative->PreparedArguments(trial.ticket);
		const auto path = trial.Settings().path;
		const auto mode = path == Path::Tagged ? ArgumentMode::Compact :
		                  path == Path::Native ? ArgumentMode::NativePosition : ArgumentMode::ResidentPosition;
		const PreparedArgs args{ buffer, mode, &trial.reader.OutputData(), trial.upload.get(), index, trial.ticket,
			trial.scene.frame, trial.serial, trial.Settings().id, flags,
			trial.reader.OutputData().stamp.frame, trial.depthEpoch, trial.ordinal };
		const ArgumentAuthority authority{
			[](void* data, ID3D11DeviceContext1* c) noexcept {
				const auto& proof = *static_cast<const Authority*>(data);
				return proof.record.context == c && proof.Current();
			}, this
		};
		const bool queued = probe.Enqueue(args, authority);
		trial.output.arguments = probe.Status();
		if (queued) {
			++totals.argumentCopies;
			trial.pendingArguments = true;
			trial.pendingHierarchyArguments = flags && trial.page &&
				trial.page->SelectedHierarchy().mode != Hierarchy::Mode::Off;
		} else {
			++totals.argumentSkips;
			if (probe.Status().phase == ArgumentPhase::Failed)
				trial.Abort("argumentCopy");
		}
	}

	void Trial::PollArguments(Serial frame) noexcept
	{
		using namespace Visibility;
		auto& probe = *resources->arguments;
		if (!pendingArguments && probe.Status().phase != ArgumentPhase::Cancelled &&
		    probe.Status().phase != ArgumentPhase::Expired)
			return;
		auto* context = resources->context.Get();
		Guard guard(context);
		const ArgumentAuthority authorization{
			[](void* data, ID3D11DeviceContext1* ctx) noexcept {
				return globals::d3d::context == ctx && static_cast<const Guard*>(data)->AtlasReady();
			}, &guard
		};
		// The driver may still own a cancelled staging slot from an older request.
		probe.Poll(context, frame, authorization);
		if (!pendingArguments)
			return;
		output.arguments = probe.Status();
		const auto& result = output.arguments;
		if (result.phase == ArgumentPhase::Pending)
			return;
		pendingArguments = false;
		const bool hierarchyReceipt = std::exchange(pendingHierarchyArguments, false);
		if (result.phase == ArgumentPhase::Expired) {
			++output.totals.late;
			return;
		}
		if (result.phase != ArgumentPhase::Ready || result.token != Settings().id) {
			Abort("argumentMismatch");
			return;
		}
		const auto& batch = result.totals;
		if (hierarchyReceipt) {
			auto& roots = output.roots;
			++roots.readbacks;
			roots.culledPackets += batch.culledPackets;
			roots.residentPackets += batch.residentPackets;
			roots.retainedPackets += batch.retainedPackets;
		}
		auto& totals = output.totals;
		++totals.argumentResults;
		totals.plannedOwners += batch.plannedOwners;
		totals.residentOwners += batch.residentOwners;
		totals.retainedOwners += batch.retainedOwners;
		totals.plannedIndices += batch.plannedIndices;
		totals.residentIndices += batch.residentIndices;
		totals.retainedIndices += batch.retainedIndices;
		totals.packetsChecked += batch.checkedPackets;
		totals.focusesCulled += batch.focusResident && !batch.focusRetained;
	}
}
