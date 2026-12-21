#include "Runtime.h"
#include "Lifecycle.h"
#include "Shaders/Bytecode.h"

namespace FramePipeline::Detail
{
	bool Resources::Initialize(const Options& options, ID3D11DeviceContext* ctx, Serial deviceEpoch)
	{
		if (!ctx || !deviceEpoch || ctx != globals::d3d::context ||
		    FAILED(ctx->QueryInterface(IID_PPV_ARGS(context.GetAddressOf()))) || context.Get() != ctx)
			return false;
		ctx->GetDevice(device.GetAddressOf());
		if (!device || device.Get() != globals::d3d::device)
			return false;
		Guard owner(context.Get());
		if (!owner.Safe() || !owner.AtlasReady())
			return false;
		Residency::Limits limits;
		limits.indexStorage = options.packing == Packing::Typed ? Residency::IndexStorage::Typed16 :
		                      options.packing == Packing::Replica ? Residency::IndexStorage::Replica16 :
		                                                            Residency::IndexStorage::Structured32;
		limits.maxMeshIndices = options.indexLimit;
		limits.backgroundPreparation = options.background;
		if (!atlas.Initialize(device.Get(), context.Get(), deviceEpoch, limits) ||
		    !pool.Initialize(device.Get(), context.Get(), true) || !owner.AtlasReady())
			return false;
		config = options;
		epoch = deviceEpoch;
		return true;
	}

	bool Trial::Active() const noexcept
	{
		return started && !failed && Settings().id && active.load(std::memory_order_acquire) == Settings().id &&
		       !terminal.load(std::memory_order_acquire) && generation.load(std::memory_order_acquire) == scene.scene &&
		       GetTickCount64() < Settings().expires;
	}

	void Trial::DiscardProofs() noexcept
	{
		proofHeads.fill(0);
		while (proofCount)
			proofs[--proofCount] = {};
		output.proof = output.verified = 0;
		pending = {};
		certified = {};
	}

	bool Trial::HasSourceProof(Sources::SourceId source) const noexcept
	{
		for (auto n = proofHeads[ProofSlot(source)]; n; n = proofNext[n - 1])
			if (proofs[n - 1].slice.source == source)
				return true;
		return false;
	}

	bool Trial::HasProof(const Binding& binding, const Slice& candidate) const noexcept
	{
		for (auto n = proofHeads[ProofSlot(candidate.source)]; n; n = proofNext[n - 1])
			if (proofs[n - 1].Matches(binding, candidate))
				return true;
		return false;
	}

	void Trial::Abort(const char* reason) noexcept
	{
		if (!failed)
			output.reason = reason;
		failed = true;
		output.proof = 0;
		terminal.store(true, std::memory_order_release);
		active.store(0, std::memory_order_release);
	}

	bool Trial::Initialize(const Options& options, Serial frame, Serial world)
	{
		if (!options.Valid() || !frame || !world || failed || started || capturing || busy || ticket)
			return false;
		const bool pilot = options.mode == Mode::Pilot;
		if (pilot && (!proofCount || certified.id != options.proof || !certified.SameVariant(options) ||
		              scene.scene != world || !resources || !output.proof))
			return false;
		if (!pilot)
			DiscardProofs();
		output = {};
		output.options = options;
		output.reason = "starting";
		LARGE_INTEGER frequency{};
		QueryPerformanceFrequency(&frequency);
		output.tickHz = frequency.QuadPart;
		if (pilot) {
			output.proof = certified.id;
			output.verified = proofCount;
		}

		owner = GetCurrentThreadId();
		if (options.UsesGpu()) {
			if (!Lifecycle::ClaimOwner()) {
				output.reason = "shutdownOwner";
				return false;
			}
			const auto sources = Sources::Read();
			if (!sources.epoch) {
				output.reason = "noSourceGeneration";
				return false;
			}
			if (!UtilityWorldCapture::SealWriterPool()) {
				output.reason = "worldWriterPoolUnqualified";
				return false;
			}
			if (!UtilityFrame::SealWriterIdentities()) {
				output.reason = "cameraUnqualified";
				return false;
			}
			if (resources && (!resources->config.SameResources(options) || resources->epoch != sources.epoch)) {
				// Never replace resources while a previous command may still consume them.
				if (!resources->pool.Collect(resources->atlas, frame) || !resources->pool.Schedule().Drained()) {
					output.reason = "waitingForRetirement";
					return false;
				}
				resources->pyramid.Close();
				resources->atlas.Close();
				resources.reset();
			}
			if (!resources) {
				auto candidate = std::make_unique<Resources>();
				if (!candidate->Initialize(options, globals::d3d::context, sources.epoch)) {
					output.reason = "resourceInitialization";
					return false;
				}
				resources = std::move(candidate);
			}
			if (options.packet && !resources->packetReplay) {
				Guard guard(resources->context.Get());
				const auto original = guard.Original();
				auto replay = std::make_unique<Parity::NativeReplay>();
				if (!guard.ReplayReady(original) || !replay->Initialize(resources->context.Get()) ||
				    !guard.ReplayReady(original)) {
					output.reason = "packetReplayInitialization";
					return false;
				}
				resources->packetReplay = std::move(replay);
			}
			if (options.path != Path::Tagged && !resources->resident.select) {
				Guard guard(resources->context.Get());
				if (!guard.AtlasOwnerInputReady() ||
				    !resources->resident.Initialize(resources->device.Get(), {
				        Shaders::SelectOwners, Shaders::NativePosition, Shaders::ResidentPosition }) ||
				    !guard.AtlasOwnerInputReady()) {
					output.reason = "ownerInputInitialization";
					return false;
				}
			}
			if (options.hoist && !resources->hoist.prepare) {
				Guard guard(resources->context.Get());
				Hoist::Kernels kernels;
				if (!guard.AtlasReady() || !kernels.Initialize(resources->device.Get()) || !guard.AtlasReady()) {
					output.reason = "clipPrograms";
					return false;
				}
				resources->hoist = std::move(kernels);
			}
			if (options.hierarchy != Visibility::Hierarchy::Mode::Off && !resources->hierarchy) {
				Guard guard(resources->context.Get());
				auto kernels = std::make_unique<Visibility::Hierarchy::Programs>();
				if (!guard.AtlasReady() || !kernels->Initialize(resources->device.Get()) || !guard.AtlasReady()) {
					output.reason = "hierarchyPrograms";
					return false;
				}
				resources->hierarchy = std::move(kernels);
			}
			if (options.readback && !resources->arguments) {
				Guard guard(resources->context.Get());
				auto probe = std::make_unique<Visibility::ArgumentProbe>();
				if (!guard.AtlasReady() || !probe->Initialize(resources->context.Get()) || !guard.AtlasReady()) {
					output.reason = "argumentReadback";
					return false;
				}
				resources->arguments = std::move(probe);
			}
			if (!worker) {
				auto next = std::make_unique<Exchange>();
				if (!Lifecycle::ClaimOwner() || !next->Start()) {
					output.reason = "workerStartup";
					return false;
				}
				worker = std::move(next);
			}
			if (!upload)
				upload = std::make_unique<PageUpload>();
			scene = { frame, world, sources.epoch, resources->atlas.Borrow().arena };
			// A new controller arm cannot inherit the prior arm's last-frame predictions.
			worker->CancelBefore(frame);
			resources->pool.StartOverlap(options.id);
			if (const auto* overlap = resources->pool.Overlap())
				output.overlap = *overlap;
		} else {
			scene = { frame, world, 0, 0 };
		}
		output.stamp = scene;
		scan = {};
		depthEpoch = paritySeek = ordinal = eligibleIndex = 0;
		submitted = closed = ranDepth = false;
		serial = frame;
		output.reason = "running";
		return started = true;
	}

	void Trial::OpenDepth(Serial epoch)
	{
		if (!epoch || !Active() || capturing || ranDepth || busy || pendingParity || output.totals.frames >= Settings().frames ||
		    owner != GetCurrentThreadId() || UtilityWorldCapture::thread.depthEpoch != epoch)
			return;
		ranDepth = true;
		++output.totals.depth;
		ordinal = eligibleIndex = 0;
		packetBridge.Reset();
		selectedCamera = 0;
		page = nullptr;
		alternative = nullptr;
		prepared = attempted = pageIndependent = submitted = false;
		if (Settings().UsesGpu()) {
			auto& gpu = *resources;
			if (gpu.context.Get() != globals::d3d::context || gpu.device.Get() != globals::d3d::device ||
			    !UtilityQueryObserver::Recheck(gpu.context.Get()) || Sources::Read().epoch != gpu.epoch) {
				++output.totals.authority;
				return;
			}
			const bool collected = gpu.pool.Collect(gpu.atlas, scene.frame);
			if (const auto* overlap = gpu.pool.Overlap())
				output.overlap = *overlap;
			if (!collected || !gpu.atlas.BeginFrame(scene.frame)) {
				Abort("gpuRetirement");
				return;
			}
			ticket = gpu.pool.Begin();
			if (!ticket) {
				++output.totals.saturated;
				return;
			}

			const auto wanted = scene.frame - 1;
			if (wanted)
				reader = worker->TryAcquire(wanted);
			if (reader && reader.OutputData().stamp.Precedes(scene)) {
				++output.totals.workerHit;
				const auto& plan = reader.OutputData();
				output.totals.planned += plan.size.instances;
				output.totals.grouped += plan.stats.grouped;
				output.totals.full += plan.stats.capacity;
				output.totals.collisions += plan.stats.collisions;
			} else {
				reader.Reset();
				++output.totals.workerMiss;
			}
			writer = worker->BeginWrite(scene.frame);
			if (writer)
				writer.InputData().Begin(scene, Settings().packet ? kPrivatePacket : PacketLimits{});
			else
				++output.totals.busy;
		}
		if (Settings().UsesPreview())
			Owners::BeginFrame(scene, Settings().UsesGpu() ? &resources->atlas : nullptr);
		depthEpoch = epoch;
		capturing = true;
	}

	void Trial::SealCpu(bool keep) noexcept
	{
		if (!writer)
			return;
		const Measure measure(output.totals.cpuPublishTicks);
		if (keep && writer.InputData().count) {
			if (writer.Commit())
				++output.totals.sealed;
		} else {
			writer.Cancel();
		}
	}

	void Trial::CloseDepth(Serial epoch) noexcept
	{
		if (!capturing || owner != GetCurrentThreadId())
			return;
		const bool valid = epoch == depthEpoch && UtilityWorldCapture::thread.depthEpoch == depthEpoch && Active() && !busy;
		if (valid && Settings().visibility == Cull::HiZ && !attempted)
			++output.totals.hizNoAttemptScopes;
		capturing = false;
		packetBridge.Reset();
		const auto preview = Settings().UsesPreview() ? Owners::EndFrame() :
		                                                Owners::PreviewReport{ .status = "single-owner" };
		output.owners = preview.status;
		output.preview = preview.counts;
		output.totals.earlySlots += preview.counts.slots;
		output.totals.confirmed += preview.counts.confirmed;
		output.totals.earlyWorld += preview.counts.exactWorld;
		if (ticket) {
			const auto use = ticket;
			ticket = {};
			if (!resources->pool.Seal(use, scene.frame))
				Abort("eventSeal");
			output.retirement = resources->pool.Schedule().Status();
			if (const auto* overlap = resources->pool.Overlap())
				output.overlap = *overlap;
			output.atlas = resources->atlas.Status();
		}
		reader.Reset();
		depthEpoch = 0;
		page = nullptr;
		alternative = nullptr;
		if (!valid || failed || Settings().seal == Seal::Depth)
			SealCpu(valid && !failed);
		if (!submitted && !pendingParity && paritySeek && eligibleIndex <= paritySeek && valid && eligibleIndex) {
			paritySeek = 0;
			++output.totals.seekWraps;
		}
		const auto previousWindow = scan.start;
		scan.Advance(scene.frame, valid && !failed);
		if (scan.start != previousWindow)
			paritySeek = 0;
		output.next = scan.start;
		closed = valid && !failed;
	}
}

namespace FramePipeline::Detail
{
	void Trial::Poll(Serial frame)
	{
		if (!pendingParity)
			return;
		auto* context = resources->context.Get();
		const auto& last = output.parity.ticket;
		const auto query = UtilityQueryObserver::Read();
		if (query.phase == UtilityQueryObserver::Phase::Certified && query.activeQueries &&
		    frame - last.lastSuccessfulPresent <= last.readbackPresents) {
			++output.totals.late;
			return;
		}
		Guard guard(context);
		if (!guard.AtlasReady() || !UtilityFrame::Stable(context)) {
			Abort("readbackAuthority");
			return;
		}
		oracle.Poll(context, frame);
		output.parity = oracle.Status();
		if (!guard.AtlasReady() || !UtilityFrame::Stable(context)) {
			Abort("readbackAuthorityLost");
			return;
		}
		const auto& result = output.parity;
		if (result.phase == Parity::Phase::AwaitingReadback)
			return;
		pendingParity = false;
		output.totals.changedPixels += result.pixels.nativeCovered;
		output.totals.differentPixels += result.pixels.depthMismatches;
		if (Settings().packet) {
			const bool countsMatch = output.packet.pendingOwners >= 2 &&
			                         result.privateNativeDraws == output.packet.pendingOwners &&
			                         result.privateCandidateDraws == 1 &&
			                         result.submittedIndices == output.packet.pendingIndices;
			if (result.phase == Parity::Phase::Verified && countsMatch && result.ticket.token == Settings().id &&
			    result.pixels.nativeCovered >= result.ticket.minCovered && !result.pixels.depthMismatches &&
			    !result.pixels.coverageMismatches && !result.pixels.stencilMismatches && !result.pixels.stencilChanged) {
				++output.totals.confirmedPackets;
				output.totals.packetIndices += output.packet.pendingIndices;
				++output.totals.passed;
			} else if (result.phase == Parity::Phase::NoCoverage && countsMatch && result.ticket.token == Settings().id) {
				++output.totals.noCoverage;
			} else {
				Abort("packetDepthMismatchOrReadback");
			}
			output.packet.pendingOwners = output.packet.pendingIndices = 0;
			return;
		}
		if (result.phase == Parity::Phase::Verified && result.ticket.token == Settings().id &&
		    result.pixels.nativeCovered >= result.ticket.minCovered && !result.pixels.depthMismatches &&
		    pending.original.vs && UtilityIdentity::Matches(pending.original.vs.Get()) &&
		    UtilityIdentity::Generation() == pending.original.shaderEpoch && resources->atlas.Validate(pending.slice) &&
		    proofCount < proofs.size()) {
			auto& head = proofHeads[ProofSlot(pending.slice.source)];
			proofNext[proofCount] = head;
			proofs[proofCount] = std::move(pending);
			head = ++proofCount;
			certified = Settings();
			output.proof = certified.id;
			output.verified = proofCount;
			++output.totals.passed;
		} else if (result.phase == Parity::Phase::NoCoverage) {
			++output.totals.noCoverage;
		} else {
			Abort("depthMismatchOrReadback");
		}
		pending = {};
	}

	void Trial::Finish(Serial frame, bool healthy)
	{
		if (!started)
			return;
		if (capturing || busy || ticket)
			Abort("missingBoundary");
		if (!healthy || scene.scene != generation.load(std::memory_order_acquire)) {
			if (!failed)
				output.reason = "sceneChange";
			DiscardProofs();
			active.store(0, std::memory_order_release);
		}
		if (started && !failed && Settings().UsesGpu() && globals::d3d::context != resources->context.Get())
			Abort("contextChange");
		SealCpu(closed && Active());
		if (worker)
			output.jobs = worker->GetStatistics();
		if (Active() && Settings().readback && resources && resources->arguments)
			PollArguments(frame);
		if (Active() && pendingParity)
			Poll(frame);
		if (output.totals.frames < Settings().frames)
			++output.totals.frames;
		const bool complete = output.totals.frames >= Settings().frames && !pendingParity && !pendingArguments;
		if (!Active() || complete || proofCount == kMaxProofs && Settings().mode == Mode::Verify) {
			if (active.exchange(0, std::memory_order_acq_rel) && !failed) {
				if (GetTickCount64() >= Settings().expires)
					output.reason = "deadline";
				else
					output.reason = complete ? "complete" : "proofCapacity";
			} else if (!failed && healthy && scene.scene == generation.load()) {
				output.reason = "stopped";
			}
			if (failed || !healthy || !complete && proofCount != kMaxProofs)
				DiscardProofs();
			Reset();
			return;
		}
		serial = frame;
		scene.frame = frame;
		output.stamp = scene;
		ranDepth = closed = false;
	}

	void Trial::Reset() noexcept
	{
		packetBridge.Reset();
		output.packet.pendingOwners = output.packet.pendingIndices = 0;
		if (resources && resources->arguments)
			resources->arguments->Cancel();
		pendingArguments = false;
		if (pendingParity)
			oracle.Cancel();
		pending = {};
		writer.Cancel();
		reader.Reset();
		// If there was no provable end, quarantine the instance until process teardown.
		if (ticket)
			Abort("unsealedLease");
		if (worker)
			worker->CancelBefore(scene.frame + 1);
		if (resources)
			resources->pyramid.Invalidate();
		page = nullptr;
		alternative = nullptr;
		started = pendingParity = capturing = prepared = closed = ranDepth = false;
	}
}
