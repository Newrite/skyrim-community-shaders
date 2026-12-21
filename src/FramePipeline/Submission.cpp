#include "Runtime.h"
#include "PassTiming.h"
#include "DrawSurvey.h"
#include "Parity/ProjectedCrop.h"

#include <utility>

namespace FramePipeline::Detail
{
	namespace
	{
		struct Invocation
		{
			bool& flag;
			explicit Invocation(bool& state) noexcept : flag(state) { flag = true; }
			~Invocation() { flag = false; }
		};

		Sources::DrawWitness Describe(const Record& p, const Binding& binding) noexcept
		{
			// Exact SE BSTriShape was witnessed by UtilityWorldCapture. The draw hook
			// rechecked its native renderer and both buffers in the same setup.
			Serial descriptor{};
			std::memcpy(&descriptor, reinterpret_cast<const std::byte*>(p.geometry) + 0x148, sizeof(descriptor));
			return { p.rendererData, binding.vertex.Get(), binding.index.Get(), descriptor, binding.stride,
				binding.count, 0, 0, 0, 0, DXGI_FORMAT_R16_UINT };
		}

		bool CheckUpload(void* cookie, Residency::SourceKey key) noexcept
		{
			const auto& proof = *static_cast<const Authority*>(cookie);
			return proof.source->id == key && proof.Current();
		}
	}

	bool Authority::Current(Capability capability) const noexcept
	{
		const auto& gpu = *trial.resources;
		return trial.Active() && trial.capturing && trial.busy && trial.ticket &&
		       trial.depthEpoch == record.depthEpoch && gpu.context.Get() == record.context &&
		       gpu.device.Get() == globals::d3d::device && UtilityWorldCapture::Current(record) &&
		       binding.shaderEpoch == UtilityIdentity::Generation() && UtilityIdentity::Matches(binding.vs.Get()) &&
		       camera == UtilityFrame::Epoch() && UtilityFrame::Matches(record.context, binding.frame.Get()) &&
		       (capability == Capability::Replay ? guard.ReplayReady(original) :
		                                           guard.AtlasReady(original, trial.Settings().path != Path::Tagged)) &&
		       Sources::ValidateDraw(source, witness, guard);
	}

	bool Authority::RepairLease() const noexcept
	{
		const auto& gpu = *trial.resources;
		return trial.Settings().mode == Mode::Pilot && trial.capturing && trial.busy && trial.ticket &&
		       trial.owner == GetCurrentThreadId() && trial.depthEpoch == record.depthEpoch &&
		       gpu.context.Get() == record.context && gpu.context.Get() == globals::d3d::context &&
		       gpu.device.Get() == globals::d3d::device && guard.AtlasReady(original, trial.Settings().path != Path::Tagged);
	}

	bool Authority::ForwardAfterRepair(const char* recovered, const char* failed) noexcept
	{
		auto& totals = trial.output.totals;
		if (RepairLease() && UtilityWorldCapture::Current(record)) {
			Binding observed;
			if (observed.Inspect(trial.resources->context.Get(), record) == UtilityTrial::Result::Ready &&
			    observed.Same(binding) && observed.cameraFirst == binding.cameraFirst &&
			    observed.cameraCount == binding.cameraCount && camera == UtilityFrame::Epoch() &&
			    utility_oracle::Inspect(record.context, binding.vs.Get(), binding.depth.Get(), binding.count) ==
			        Parity::Reason::None && RepairLease() && UtilityWorldCapture::Current(record) &&
			    camera == UtilityFrame::Epoch()) {
				original(record.context, binding.count, 0, 0);
				++totals.original;
				trial.Abort(recovered);
				return true;
			}
		}
		++totals.restoreFailures;
		++totals.terminalSkipped;
		trial.Abort(failed);
		return true;
	}

	DrawScope Authority::Scope() noexcept
	{
		const Transport::GraphicsBaseline live{
			binding.vs.Get(), binding.layout.Get(), binding.index.Get(), DXGI_FORMAT_R16_UINT, 0
		};
		return { trial.resources->context.Get(), target ? target->original : live,
			{ binding.frame.Get(), binding.cameraFirst, binding.cameraCount },
			[](void* data) noexcept {
				const auto& state = *static_cast<const Authority*>(data);
				// The single-owner crop already rechecks this same physical
				// authority immediately before its live output inspection.
				if (state.target && state.target->SharesLease({ Recheck, data }, state.record.context, state.original))
					return state.target->Current();
				return state.Current() && (!state.target || state.target->Current());
			}, this, true,
			[](void* data) noexcept { return static_cast<const Authority*>(data)->RepairLease(); } };
	}

	bool Authority::Recheck(void* cookie, ID3D11DeviceContext* context, OriginalDraw original) noexcept
	{
		const auto& self = *static_cast<const Authority*>(cookie);
		return self.record.context == context && self.original == original && self.Current();
	}

	bool Trial::Process(const Record* capture, ID3D11DeviceContext* ctx, OriginalDraw original, bool exclusive, Word& suffix, Word setupNegative)
	{
		if (!capturing || owner != GetCurrentThreadId())
			return false;
		auto& totals = output.totals;
		if (busy) {
			if (privateState)
				++totals.terminalSkipped;
			Abort("reentrantDraw");
			return privateState;
		}
		if (!Active())
			return false;
		++totals.drawEntries;
		++ordinal;
		if (!capture) {
			if (setupNegative && output.setupSieve.enabled) {
				++output.setupSieve.matchedNative;
				// Charge a possible original World transaction conservatively.
				// The exclusion itself carries no World data or submission authority.
				if (exclusive && original && ticket && resources && ctx == resources->context.Get() &&
				    setupNegative <= Settings().indexLimit) {
					++output.setupSieve.budgetCandidates;
					output.setupSieve.budgetSlots += scan.Admit(Settings().scans);
				}
			}
			return false;
		}
		++totals.records;
		const auto& p = *capture;
		if (Settings().mode == Mode::Stock) {
			DrawSurvey::ObserveStack(Transport::StackObserver::Stage::Utility, ctx);
			return false;
		}
		if (!exclusive || !original || !ticket || !resources || p.depthEpoch != depthEpoch ||
		    ctx != p.context || ctx != resources->context.Get() || !UtilityTrial::Finite(p.words) ||
		    p.indexCount > Settings().indexLimit) {
			++totals.rejected;
			return false;
		}
		if (!scan.Admit(Settings().scans))
			return false;
		++totals.scanned;
		const Measure measure(totals.cpuCaptureTicks);
		const Invocation call(busy);
		bool filtered{};
		const auto source = Sources::Acquire(p.rendererData, &filtered);
		if (!source) {
			totals.filteredSource += filtered;
			++totals.missingSource;
			return false;
		}

		// Retain the same early source filter. The first matching proof is
		// only a possible source of immutable widths for already pinned buffers.
		const Proof* sourceProof{};
		if (Settings().mode == Mode::Pilot && Settings().prefilter) {
			sourceProof = FindSourceProof(source->id);
			if (!sourceProof) {
				++totals.unprovedSource;
				return false;
			}
		}

		auto& gpu = *resources;
		const auto queryCamera = UtilityFrame::Epoch();
		Guard guard(gpu.context.Get(), original, Settings().path != Path::Tagged);
		if (!guard.Safe() || !UtilityWorldCapture::Current(p)) {
			++totals.authority;
			return false;
		}
		++totals.guarded;
		Binding binding;
		Sources::DrawWitness witness;
		bool sourceValid{};
		auto& reuse = output.bindingReuse;
		const auto inspected = reuse.enabled ?
			binding.InspectSource(gpu.context.Get(), p, bindingWidths, reuse, source, guard, witness, sourceValid,
				sourceProof ? &sourceProof->original : nullptr, Describe) :
			binding.Inspect(gpu.context.Get(), p);
		++output.binding[static_cast<std::size_t>(inspected)];
		if (inspected != UtilityTrial::Result::Ready)
			return false;
		if (!reuse.enabled) {
			witness = Describe(p, binding);
			sourceValid = Sources::ValidateDraw(source, witness, guard);
		}
		if (!sourceValid) {
			++totals.badSource;
			return false;
		}
		if (!Sources::LayoutMatches(binding.layout.Get(), guard)) {
			++totals.badLayout;
			return false;
		}
		Authority proof{ *this, guard, original, p, binding, source, witness, queryCamera };
		auto resident = gpu.atlas.Lookup(source->id);
		if (!resident) {
			if (Settings().background) {
				const auto queued = gpu.atlas.Queue(source);
				if (queued == Residency::QueueResult::Queued) {
					++totals.asyncRequests;
					return false;
				}
				if (queued != Residency::QueueResult::Pending) {
					++totals.workerQueueDrops;
					return false;
				}
			}
			if (!gpu.pool.Use(ticket)) {
				Abort("invalidUploadTicket");
				return false;
			}
			const Residency::UploadAuthority validation{ CheckUpload, &proof };
			const auto receipt = Settings().background ?
			                         gpu.atlas.AdmitReady(source, ticket.serial, validation) :
			                         gpu.atlas.Admit(Residency::SourcePayload::From(*source), ticket.serial, validation);
			if (receipt.status == Residency::Admission::Pending) {
				++totals.waitingForMesh;
				return false;
			}
			if (!receipt.slice) {
				++totals.admissionDrops;
				return false;
			}
			++totals.warmAdmissions;
			resident = receipt.slice;
		}

		const RenderProxy originalProxy{ *resident, { binding.shaderEpoch, kTechnique }, p.words,
			p.absolute, p.origin, depthEpoch, 0, ordinal, true };
		auto proxy = originalProxy;
		Word actualOwner{};
		// A zero bucket is an explicit fence, so this path cannot merge owners.
		if (Settings().UsesPreview())
			proxy.bucket = Owners::Confirm(proxy, p, Settings().packet ? &actualOwner : nullptr);
		if (writer && writer.InputData().Append(proxy)) {
			++totals.appended;
			if (output.detached.enabled && writer.InputData().detached)
				writer.InputData().detached->Add(source, proxy);
		}
		if (!reader)
			return false;
		const auto& plan = reader.OutputData();
		const auto expected = Settings().packet ? packetBridge.Expected(proxy, actualOwner) : kMissing;
		const bool expectedMatches = expected < plan.size.instances &&
		                             plan.Matches(expected, proxy, PredictWorld(plan.rows[expected], p.origin));
		auto index = expectedMatches ? expected : kMissing;
		if (index == kMissing && Settings().packet && actualOwner && !pendingParity && !submitted)
			index = plan.FindPacketHead(proxy);
		if (index == kMissing)
			index = plan.Find(proxy);
		if (index == kMissing) {
			++totals.absent;
			return false;
		}
		if (!expectedMatches && !plan.Matches(index, proxy, PredictWorld(plan.rows[index], p.origin))) {
			++totals.changedWorld;
			return false;
		}
		++totals.matched;
		if (!Settings().CanDispatch() || pendingParity || submitted)
			return false;

		if (Settings().packet) {
			proof.index = index;
			return VerifyPacket(proof, proxy, actualOwner);
		}
		const bool verified = HasProof(binding, *resident);
		if (Settings().mode == Mode::Pilot && !verified) {
			++totals.proofMiss;
			return false;
		}
		if (Settings().mode == Mode::Verify && (verified || eligibleIndex++ < paritySeek))
			return false;
		const auto reason = utility_oracle::Inspect(ctx, binding.vs.Get(), binding.depth.Get(), binding.count);
		if (reason != Parity::Reason::None) {
			++output.rejected[static_cast<std::size_t>(reason)];
			return false;
		}

		if (!attempted && ordinal < Settings().hizMinOrdinal) {
			++totals.hizDeferredOwners;
			return false;
		}

		proof.index = index;
		if (!prepared && !attempted && !proof.Prepare(proxy)) {
			if (proof.preparationRepaired)
				return proof.ForwardAfterRepair("computeRestoreRecovered", "computeNativeFallback");
			return failed && output.totals.restoreFailures;
		}
		// A single Pilot checks live authority immediately before BeginDrawOnly.
		// Between this point and that check it only reads render-owner metadata.
		const bool pilotPreflight = Settings().mode == Mode::Pilot && !Settings().hizSuffix;
		if (!prepared || queryCamera != selectedCamera || !upload->Matches(plan, index, proxy) ||
		    !gpu.atlas.Validate(proxy.slice) || (!pilotPreflight && !proof.Current())) {
			++totals.unavailable;
			return false;
		}
		if (Settings().hizSuffix && SuffixScopeCurrent() && ordinal > suffixCut.key.cut &&
		    queryCamera == suffixCut.camera && binding.depth.Get() == suffixCut.depth.Get() &&
		    gpu.arguments->TracksSuffix(suffixCut.key)) {
			suffixDraw.emplace(SuffixDraw{ p, binding, source, witness, ordinal, index });
			suffix = ordinal;
		}
		if (Settings().mode == Mode::Verify)
			return proof.Verify(proxy);
		if (Settings().mode == Mode::Pilot)
			return proof.Pilot(proxy);
		return false;
	}
	bool Trial::SuffixScopeCurrent() const noexcept
	{
		const auto& key = suffixCut.key;
		return key.token && key.token == Settings().id && key.flags == Settings().RequiredSuffixFlags() &&
		       key.depthEpoch == depthEpoch && key.frame == scene.frame && key.ticket == ticket.serial &&
		       reader && key.planFrame == reader.OutputData().stamp.frame;
	}

	bool Trial::ForwardSuffix(Word issuedOrdinal, ID3D11DeviceContext* ctx, OriginalDraw original,
		UINT count, UINT first, INT base) noexcept
	{
		if (!suffixDraw || suffixDraw->ordinal != issuedOrdinal || issuedOrdinal != ordinal)
			return false;
		const auto draw = std::exchange(suffixDraw, std::nullopt);
		const auto key = suffixCut.key;
		if (!Active() || !capturing || busy || first || base || count != draw->record.indexCount ||
		    !SuffixScopeCurrent() ||
		    ctx != draw->record.context || !resources || ctx != resources->context.Get() ||
		    !resources->arguments->TracksSuffix(key) || !UtilityWorldCapture::Current(draw->record))
			return false;
		Guard guard(resources->context.Get(), original, false);
		if (!guard.Safe())
			return false;
		const Invocation call(busy);
		Binding binding;
		if (binding.Inspect(resources->context.Get(), draw->record) != UtilityTrial::Result::Ready ||
		    !draw->binding.Same(binding) || binding.cameraFirst != draw->binding.cameraFirst ||
		    binding.cameraCount != draw->binding.cameraCount ||
		    binding.depth.Get() != suffixCut.depth.Get() ||
		    utility_oracle::Inspect(ctx, binding.vs.Get(), binding.depth.Get(), count) != Parity::Reason::None)
			return false;
		D3D11_VIEWPORT viewports[2]{};
		UINT viewCount{ 2 };
		ctx->RSGetViewports(&viewCount, viewports);
		const auto& v = viewports[0];
		const Visibility::Viewport viewport{ v.TopLeftX, v.TopLeftY, v.Width, v.Height, v.MinDepth, v.MaxDepth };
		ComPtr<ID3D11RasterizerState> raster;
		ctx->RSGetState(raster.GetAddressOf());
		const Authority proof{ *this, guard, original, draw->record, binding, draw->source, draw->witness, suffixCut.camera };
		if (viewCount != 1 || viewport != suffixCut.viewport || raster.Get() != suffixCut.raster.Get() || !proof.Current())
			return false;

		original(ctx, count, first, base);
		if (ordinal == issuedOrdinal && SuffixScopeCurrent() && proof.Current())
			resources->arguments->NoteSuffix(key, issuedOrdinal, draw->index, count);
		return true;
	}
}

namespace FramePipeline::Detail
{
	bool Authority::PopulateVisibility(VisibilityInput& input, Visibility::PyramidReceipt& receipt)
	{
		auto& gpu = *trial.resources;
		const auto& options = trial.Settings();
		if (options.visibility == Cull::None)
			return true;
		auto* c = gpu.context.Get();
		auto& draw = input.draw;
		auto& stamp = draw.stamp;
		stamp = { trial.scene.frame, record.depthEpoch, camera, record.depthEpoch,
			gpu.device.Get(), c, binding.depth.Get(), {}, {} };
		ComPtr<ID3D11Resource> depthResource;
		ComPtr<ID3D11Texture2D> texture;
		binding.depth->GetResource(depthResource.GetAddressOf());
		auto& totals = trial.output.totals;
		if (!depthResource || FAILED(depthResource.As(&texture))) {
			++totals.visibilityResource;
			return true;
		}
		D3D11_TEXTURE2D_DESC desc{};
		texture->GetDesc(&desc);
		UINT count = 2;
		D3D11_VIEWPORT viewports[2]{};
		c->RSGetViewports(&count, viewports);
		if (count != 1 || desc.SampleDesc.Count != 1) {
			totals.visibilityViewport += count != 1;
			totals.visibilitySamples += desc.SampleDesc.Count != 1;
			return true;
		}
		const auto& viewport = viewports[0];
		stamp.target = { desc.Width, desc.Height };
		stamp.viewport = { viewport.TopLeftX, viewport.TopLeftY, viewport.Width, viewport.Height,
			viewport.MinDepth, viewport.MaxDepth };
		ComPtr<ID3D11RasterizerState> raster;
		c->RSGetState(raster.GetAddressOf());
		bool unbiased = true;
		if (raster) {
			D3D11_RASTERIZER_DESC d{};
			raster->GetDesc(&d);
			totals.depthClipOff += !d.DepthClipEnable;
			totals.depthBias += d.DepthBias != 0;
			totals.slopeBias += d.SlopeScaledDepthBias != 0.0f;
			totals.biasClamp += d.DepthBiasClamp != 0.0f;
			// Depth bias follows XY clipping. The shader requires every corner
			// strictly inside 0 < Z < W, even when Z clipping is disabled.
			// A nonzero clamp cannot change a bias of zero.
			unbiased = !d.DepthBias && d.SlopeScaledDepthBias == 0.0f;
		}
		// The guarded caller just proved PS-null D24, LESS/LE, one viewport, no stencil,
		// no predication, exact native layout, no SO or writable auxiliary outputs.
		draw.direction = Visibility::DepthDirection::Forward;
		draw.format = Visibility::DepthFormat::D24Unorm;
		draw.firstOrdinal = trial.ordinal;
		draw.ordinaryUtility = draw.exactPositionInputs = draw.currentBounds = draw.ordinaryRaster = true;
		input.requested = Visibility::Side;
		if (options.visibility != Cull::HiZ)
			return true;

		// This snapshot is for the current owner's prepare-only experiment. No proof
		// extends it across other engine commands or into private cleared crops.
		if (options.mode != Mode::Prepare || !draw.firstOrdinal)
			return false;
		if (!unbiased) {
			++totals.unsupportedDepthBias;
			return true;
		}
		if (!gpu.pyramidExtent.width) {
			const auto& kernels = gpu.pool.Programs();
			if (!gpu.pyramid.Initialize(c, { kernels.base.Get(), kernels.reduce.Get(), kernels.pair.Get() })) {
				++totals.pyramidSkips;
				return true;
			}
		}
		if (gpu.pyramidExtent != stamp.target) {
			if (!gpu.pyramid.Prepare(stamp.target, Visibility::DepthFamily::D24S8)) {
				++totals.pyramidSkips;
				gpu.pyramid.Close();
				gpu.pyramidExtent = {};
				return true;
			}
			gpu.pyramidExtent = stamp.target;
		}
		if (!guard.HiZDeviceReady()) {
			trial.Abort("hizDeviceOwnership");
			return false;
		}
		const auto earlier = draw.firstOrdinal - 1;
		const auto timing = PassTiming::Begin("FramePipelineGPU::DepthCopyAndPyramid", true);
		const auto built = gpu.pyramid.Build({ stamp, binding.depth.Get(), nullptr, earlier, draw.firstOrdinal, draw.direction, true,
			{ [](void* data, const Visibility::ViewStamp& key) noexcept {
				const auto& proof = *static_cast<const Authority*>(data);
				return proof.Current() && key.frame == proof.trial.scene.frame && key.depthEpoch == proof.record.depthEpoch &&
				       key.projectionGeneration == proof.camera && key.depthTarget == proof.binding.depth.Get();
			}, this } });
		if (built.status == Visibility::BuildStatus::Built)
			PassTiming::End(timing);
		trial.output.pyramidReason = static_cast<Word>(built.status);
		totals.pyramidCopies += built.copied;
		totals.pyramidDispatches += built.dispatches;
		if (built.status == Visibility::BuildStatus::RestoreFailed) {
			++totals.restoreFailures;
			trial.Abort("pyramidRestore");
			return false;
		}
		if (built.status == Visibility::BuildStatus::Built && built.receipt.published &&
		    built.receipt.lastOccluderOrdinal == earlier && Current()) {
			receipt = built.receipt;
			input.view = gpu.pyramid.Borrow(receipt);
			if (input.view) {
				++totals.pyramidBuilds;
				draw.monotoneDepth = true;
				input.pyramid = &receipt;
				input.requested |= Visibility::HierarchicalDepth;
				return true;
			}
		}
		++totals.pyramidSkips;
		return true;
	}

	bool Authority::Prepare(const RenderProxy& current)
	{
		auto& gpu = *trial.resources;
		auto& totals = trial.output.totals;
		const auto& plan = trial.reader.OutputData();
		const auto& options = trial.Settings();
		const Measure measure(totals.cpuDispatchTicks);
		trial.attempted = true;
		const bool hiz = options.visibility == Cull::HiZ;
		const auto deviceCurrent = [&] {
			if (!hiz || guard.HiZDeviceReady())
				return true;
			trial.Abort("hizDeviceOwnership");
			return false;
		};
		if (!deviceCurrent() || !Current() || !gpu.pool.Use(trial.ticket))
			return false;
		++totals.pageCalls;
		const bool valid = trial.upload->Prepare(plan, trial.scene, current.origin, gpu.atlas, trial.ticket);
		auto& pageCpu = trial.output.pageCpu;
		if (pageCpu.enabled) {
			pageCpu.sliceChecks += trial.upload->sliceChecks;
			pageCpu.reusedChecks += trial.upload->reusedChecks;
			if (trial.upload->borrowed.Valid()) {
				++pageCpu.borrowedPages;
				pageCpu.borrowedRows += trial.upload->available;
			}
		}
		totals.stale += trial.upload->stale;
		totals.rebased += trial.upload->rebased;
		if (!valid || !trial.upload->Matches(plan, index, current))
			return false;
		const auto views = gpu.atlas.Borrow();
		const Invocation scratch(trial.privateState);
		VisibilityInput input{};
		Visibility::PyramidReceipt receipt{};
		if (!PopulateVisibility(input, receipt))
			return false;
		CommandResult result;
		Visibility::Dispatch selected;
		Visibility::Hierarchy::Selection hierarchySelection;
		Word bytes = 0;
		if (!deviceCurrent())
			return false;
		if (options.path == Path::Tagged) {
			trial.page = gpu.pool.Page(trial.ticket);
			if (!trial.page) {
				trial.Abort("pageAllocation");
				return false;
			}
			if (options.hierarchy != Visibility::Hierarchy::Mode::Off) {
				auto& roots = trial.output.roots;
				++roots.attempts;
				for (Word i = 0; i < plan.size.packets; ++i) {
					const auto count = plan.packets[i].count;
					roots.tested += count >= Visibility::Hierarchy::MinRootOwners && count <= kPacketWidth;
				}
				if (!Current()) {
					++totals.authority;
					return false;
				}
				if (!trial.page->AllocateHierarchy(gpu.device.Get())) {
					++roots.allocationFailures;
					++totals.pageFailed;
					return false;
				}
			}
			if (!deviceCurrent())
				return false;
			const auto timing = PassTiming::Begin("FramePipelineGPU::TaggedPage", true);
			result = trial.page->Prepare(Scope(), gpu.pool.Programs(), views, plan, *trial.upload, input, trial.ticket,
				HoistInput(), { gpu.hierarchy.get(), options.hierarchy });
			if (result.status == CommandStatus::Dispatched && !result.restoreFailed)
				PassTiming::End(timing);
			hierarchySelection = trial.page->SelectedHierarchy();
			selected = trial.page->Selected();
			bytes = trial.page->UploadedBytes();
		} else {
			const auto slot = trial.ticket.slot;
			auto& page = gpu.alternatives[slot];
			if (!gpu.allocated[slot]) {
				if (!page.Allocate(gpu.device.Get())) {
					trial.Abort("positionPageAllocation");
					return false;
				}
				gpu.allocated[slot] = true;
			}
			if (!deviceCurrent())
				return false;
			trial.alternative = &page;
			const auto mode = options.path == Path::Native ? Transport::ResidentMode::NativePosition :
			                                                Transport::ResidentMode::ResidentPosition;
			const auto timing = PassTiming::Begin("FramePipelineGPU::PositionPage", true);
			result = page.Prepare(Scope(), gpu.resident, views, plan, *trial.upload, input, trial.ticket, mode, HoistInput());
			if (result.status == CommandStatus::Dispatched && !result.restoreFailed)
				PassTiming::End(timing);
			selected = page.Selected();
			bytes = page.UploadedBytes();
		}
		++trial.output.commands[static_cast<std::size_t>(result.status)];
		totals.uploadedBytes += bytes;
		if (result.restoredAfterFailure) {
			preparationRepaired = true;
			return false;
		}
		if (result.restoreFailed) {
			++totals.restoreFailures;
			if (!options.packet)
				++totals.terminalSkipped;
			trial.Abort("computeRestore");
			return false;
		}
		if (result.status != CommandStatus::Dispatched || result.hoisted != options.hoist || !Current()) {
			++totals.pageFailed;
			return false;
		}
		totals.hoistPrepared += result.hoisted;
		totals.hoistDispatch += result.hoistDispatch;
		const bool hasScatter = options.path == Path::Tagged && hierarchySelection.mode != Visibility::Hierarchy::Mode::RootsOnly;
		totals.dispatched += 1 + hasScatter + result.hoistDispatch;
		const auto flags = selected.constants.flags;
		if (options.hierarchy != Visibility::Hierarchy::Mode::Off) {
			auto& roots = trial.output.roots;
			roots.actual = hierarchySelection.mode;
			if (flags && hierarchySelection.mode != Visibility::Hierarchy::Mode::Off) {
				roots.prepared += hierarchySelection.occupancy.roots;
				roots.availableOwners += hierarchySelection.occupancy.residentOwners;
				roots.availableIndices += hierarchySelection.occupancy.residentIndices;
			}
		}
		totals.noCull += !flags;
		totals.side += (flags & Visibility::Side) != 0;
		totals.hiz += (flags & Visibility::HierarchicalDepth) != 0;
		trial.output.visibilityStatus = static_cast<Word>(selected.status);
		InspectArguments(flags, input.draw.stamp);
		trial.pageIndependent = !(flags & Visibility::HierarchicalDepth) && options.hierarchy == Visibility::Hierarchy::Mode::Off;
		trial.selectedCamera = camera;
		trial.prepared = true;
		return true;
	}

	CommandResult Authority::Draw() noexcept
	{
		auto& gpu = *trial.resources;
		if (!trial.prepared || !trial.reader || !trial.pageIndependent || camera != trial.selectedCamera ||
		    index == kMissing || !trial.ticket)
			return { CommandStatus::Unready };
		// Until the page's full pre-Begin proof, only inspect the held
		// plan and CPU-side atlas metadata under this owner scope.
		const auto& plan = trial.reader.OutputData();
		if (index >= plan.size.instances || !trial.upload->AvailableFor(plan) || !trial.upload->BoundsFor(plan)[index].count ||
		    !gpu.atlas.Validate(plan.rows[index].slice) || trial.upload->WorldsFor(plan)[index] != record.words)
			return { CommandStatus::Unready };
		const auto views = gpu.atlas.Borrow();
		if (trial.page)
			return trial.page->Draw(Scope(), gpu.pool.Programs(), views, trial.ticket, plan.OwnerOffset(index), HoistInput());
		if (trial.alternative)
			return trial.alternative->Draw(Scope(), gpu.resident, views, plan, trial.ticket, index,
				{ binding.count, 0, 0 }, HoistInput());
		return { CommandStatus::Unready };
	}
}

namespace FramePipeline::Detail
{
	Parity::Result Authority::PrivateCommand(void* cookie, const Parity::PrivateDraw& comparison) noexcept
	{
		auto& proof = *static_cast<Authority*>(cookie);
		if (!proof.trial.privateState || !comparison.Current() || proof.target ||
		    comparison.context != proof.trial.resources->context.Get())
			return {};
		proof.target = &comparison;
		const auto result = proof.Draw();
		proof.target = nullptr;
		++proof.trial.output.commands[static_cast<std::size_t>(result.status)];
		proof.trial.output.totals.hoistDraws += result.hoisted && result.issued;
		if (result.restoreFailed)
			++proof.trial.output.totals.restoreFailures;
		return { result.issued, !result.restoreFailed,
			result.status == CommandStatus::Issued && result.hoisted == proof.trial.Settings().hoist };
	}

	bool Authority::Verify(const RenderProxy& current)
	{
		if (!trial.pageIndependent || trial.pendingParity || trial.submitted || !Current())
			return false;
		auto& report = trial.output;
		auto& totals = report.totals;
		const auto& config = trial.Settings();
		const Measure measure(totals.cpuSubmitTicks);
		const auto cursor = (config.cursor + static_cast<Word>(totals.privatePairs)) % utility_oracle::kCursorCount;
		const Parity::Ticket request{ config.id, trial.serial, trial.depthEpoch, trial.serial,
			256, cursor, config.indexLimit };
		auto* c = trial.resources->context.Get();
		if (!trial.oracle.Arm(c, request)) {
			trial.Abort("comparisonAllocation");
			return false;
		}
		const Parity::Lease lease{
			trial.serial, trial.depthEpoch, binding.vs.Get(), binding.depth.Get(), original, Recheck, this
		};
		const Invocation scratch(trial.privateState);
		Parity::ProjectionWords view{};
		const bool focus = !binding.cameraFirst && UtilityFrame::ReadProjection(c, binding.frame.Get(), camera, view);
		const Parity::CropProjection crop{ *source, record.words, view };
		const auto timing = PassTiming::Begin("FramePipelineGPU::PrivateDepthPair", true);
		const bool queued = trial.oracle.TryCompare(c, binding.count, lease,
			{ PrivateCommand, this, true, focus ? &crop : nullptr });
		if (queued)
			PassTiming::End(timing);
		report.parity = trial.oracle.Status();
		const auto reason = report.parity.reason;
		if (reason == Parity::Reason::RestoreMismatch || totals.restoreFailures ||
		    !UtilityTrial::Bound(c, binding.vs.Get(), nullptr)) {
			if (!totals.restoreFailures)
				++totals.restoreFailures;
			++totals.terminalSkipped;
			trial.Abort("comparisonRestore");
			return true;
		}
		if (reason == Parity::Reason::RestoreRecovered || !Current()) {
			trial.Abort("comparisonAuthority");
			return false;
		}
		if (!queued) {
			if (report.parity.privateDraws || report.parity.phase == Parity::Phase::Failed)
				trial.Abort("comparisonSubmission");
			trial.oracle.Cancel();
			return false;
		}
		++totals.privatePairs;
		if (report.parity.region.focused)
			++totals.projectedCrops;
		else
			++totals.fallbackCrops;
		trial.pendingParity = trial.submitted = true;
		trial.pending = { binding, current.slice };
		trial.paritySeek = trial.eligibleIndex;
		// The crop pair is private. Both still need the original game draw.
		return false;
	}

	bool Authority::Pilot(const RenderProxy& current) noexcept
	{
		const auto& options = trial.Settings();
		auto& report = trial.output;
		const auto& plan = trial.reader.OutputData();
		if (!options.proof || trial.certified.id != options.proof || !options.SameVariant(trial.certified) ||
		    !trial.HasProof(binding, current.slice) || !trial.upload->Matches(plan, index, current) ||
		    !trial.pageIndependent) {
			++report.totals.proofMiss;
			return false;
		}
		// The page checks live authority before its first graphics getter.
		// A denial at that point can still forward the untouched stock draw.
		const Measure measure(report.totals.cpuSubmitTicks);
		CommandResult result;
		{
			const Invocation scratch(trial.privateState);
			result = Draw();
		}
		if (result.preflightDenied && !options.hizSuffix) {
			++report.totals.unavailable;
			return false;
		}
		++report.commands[static_cast<std::size_t>(result.status)];
		if (result.issued) {
			++report.totals.draws;
			// A raster-domain-dependent cull belongs only to the proving current owner.
			// A precomputed clip row also depends on the exact b12 contents at dispatch.
			trial.submitted = options.visibility != Cull::None || options.hoist;
			report.totals.hoistDraws += result.hoisted;
		}
		if (result.restoredAfterFailure) {
			if (!result.issued)
				return ForwardAfterRepair("pilotRestoreRecovered", "pilotNativeFallback");
			trial.Abort("pilotRestoreRecoveredAfterIssue");
			return true;
		}
		if (result.restoreFailed) {
			++report.totals.restoreFailures;
			if (!result.issued)
				++report.totals.terminalSkipped;
			trial.Abort("pilotRestore");
			return true;
		}
		if (result.status != CommandStatus::Issued || !result.issued || result.hoisted != options.hoist)
			trial.Abort("pilotSubmission");
		return result.issued;
	}
}
