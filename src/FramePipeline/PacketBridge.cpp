#include "PacketBridge.h"

#include "Runtime.h"
#include "PassTiming.h"
#include "Parity/ProjectedCrop.h"

#include <bit>
#include <filesystem>

namespace FramePipeline::Detail
{
	bool PacketFullTargetRequested() noexcept
	{
		static const bool requested = [] {
			std::error_code error;
			return std::filesystem::is_regular_file(
				"Data/SKSE/Plugins/CommunityShaders/FramePipelinePacketFullTarget.enable", error);
		}();
		return requested;
	}

	Word PacketBridge::Expected(const RenderProxy& draw, Word actualOrdinal) const noexcept
	{
		return next != kMissing && bucket && bucket == draw.bucket && draw.ordinal > ordinal &&
		               draw.ordinal - ordinal == 1 && actualOrdinal > nativeOrdinal &&
		               actualOrdinal - nativeOrdinal == 1 ?
		           next : kMissing;
	}

	void PacketBridge::Reset() noexcept
	{
		collection.Reset();
		next = kMissing;
	}

	namespace
	{
		static_assert(kPrivatePacket.owners <= Parity::MaxReplayOwners && kPrivatePacket.indices <= utility_oracle::kMaxIndices);

		struct RasterState
		{
			ComPtr<ID3D11RasterizerState> raster;
			ComPtr<ID3D11DepthStencilState> depth;
			ComPtr<ID3D11BlendState> blend;
			UINT stencil{}, mask{};
		};

		RasterState ReadRaster(ID3D11DeviceContext1& context) noexcept
		{
			RasterState state;
			float blendFactor[4]{};
			context.RSGetState(state.raster.GetAddressOf());
			context.OMGetDepthStencilState(state.depth.GetAddressOf(), &state.stencil);
			context.OMGetBlendState(state.blend.GetAddressOf(), blendFactor, &state.mask);
			return state;
		}

		Owners::PrivateDepthKey LiveKey(const Authority& proof, const RenderProxy& draw,
			RasterState& raster) noexcept
		{
			auto& context = *proof.trial.resources->context.Get();
			std::array<D3D11_VIEWPORT, 2> views{};
			UINT viewCount = static_cast<UINT>(views.size());
			context.RSGetViewports(&viewCount, views.data());
			if (viewCount != 1)
				return {};
			raster = ReadRaster(context);
			const auto& scene = proof.trial.scene;
			const auto& bind = proof.binding;
			return { scene.frame, scene.scene, scene.device, scene.arena, proof.trial.Settings().id,
				draw.depthEpoch, draw.bucket, proof.camera, bind.shaderEpoch,
				reinterpret_cast<std::uintptr_t>(&context), reinterpret_cast<std::uintptr_t>(bind.vs.Get()),
				reinterpret_cast<std::uintptr_t>(bind.depth.Get()), reinterpret_cast<std::uintptr_t>(bind.frame.Get()),
				reinterpret_cast<std::uintptr_t>(raster.raster.Get()), reinterpret_cast<std::uintptr_t>(raster.depth.Get()),
				reinterpret_cast<std::uintptr_t>(raster.blend.Get()), draw.origin,
				std::bit_cast<std::array<Word, 6>>(views[0]), bind.cameraFirst, bind.cameraCount, raster.mask, raster.stencil };
		}

		struct ScratchScope
		{
			bool& live;
			explicit ScratchScope(bool& value) noexcept : live(value) { live = true; }
			~ScratchScope() { live = false; }
		};

		bool SameLive(Authority& proof, const RenderProxy& draw, const Owners::PrivateDepthKey& key) noexcept
		{
			Binding observed;
			auto* context = proof.trial.resources->context.Get();
			if (observed.Inspect(context, proof.record) != UtilityTrial::Result::Ready ||
			    !observed.Same(proof.binding) || observed.cameraFirst != key.cameraFirst ||
			    observed.cameraCount != key.cameraCount)
				return false;
			RasterState raster;
			return LiveKey(proof, draw, raster) == key;
		}

		struct Shot
		{
			Authority& proof;
			const Owners::PrivateDepthKey& key;
			PacketBridge::Collection::Draws draws;
			PacketBridge::Collection::Proofs pins;
			Word packet;
			std::array<Parity::ReplayOwner, Parity::MaxReplayOwners> replay;

			[[nodiscard]] bool Current() const noexcept
			{
				return proof.Current(Authority::Capability::Replay);
			}

			[[nodiscard]] bool SameRaster() const noexcept
			{
				const auto live = ReadRaster(*proof.trial.resources->context.Get());
				const auto& last = pins.back();
				return live.raster.Get() == last.raster.Get() && live.depth.Get() == last.depth.Get() &&
				       live.blend.Get() == last.blend.Get() && live.stencil == key.stencilReference &&
				       live.mask == key.sampleMask;
			}

			[[nodiscard]] bool Member(Word lane) const noexcept
			{
				if (lane >= pins.size())
					return false;
				const auto& pin = pins[lane];
				const auto& draw = draws[lane];
				return proof.trial.resources->atlas.Validate(draw.slice) && pin.source &&
				       pin.source->id == draw.slice.source && Sources::ValidateDraw(pin.source, pin.witness, proof.guard) &&
				       Sources::LayoutMatches(pin.binding.layout.Get(), proof.guard);
			}

			[[nodiscard]] bool AllMembers() const noexcept
			{
				for (Word i = 0; i < pins.size(); ++i)
					if (!Member(i))
						return false;
				return true;
			}

			static bool Recheck(void* cookie, ID3D11DeviceContext* context, OriginalDraw original) noexcept
			{
				const auto& shot = *static_cast<const Shot*>(cookie);
				return shot.proof.record.context == context && shot.proof.original == original &&
				       shot.Current() && shot.SameRaster();
			}

			static Parity::ReplayResult Reference(void* cookie, const Parity::PrivateDraw& draw) noexcept
			{
				auto& shot = *static_cast<Shot*>(cookie);
				const Parity::ReplayRequest request{
					std::span<const Parity::ReplayOwner>(shot.replay.data(), shot.pins.size()), shot.proof.original,
					[](void* data, UINT lane) noexcept {
						const auto& state = *static_cast<const Shot*>(data);
						return state.Current() && state.Member(lane);
					}, &shot
				};
				return shot.proof.trial.resources->packetReplay->Issue(draw, request);
			}

			static Parity::Result Candidate(void* cookie, const Parity::PrivateDraw& draw) noexcept
			{
				auto& shot = *static_cast<Shot*>(cookie);
				auto& proof = shot.proof;
				auto& trial = proof.trial;
				if (!trial.privateState || !draw.Current() || proof.target || !shot.Current() || !shot.AllMembers())
					return {};
				proof.target = &draw;
				auto& gpu = *trial.resources;
				const auto& plan = trial.reader.OutputData();
				const auto result = trial.page->Draw(proof.Scope(), gpu.pool.Programs(), gpu.atlas.Borrow(),
					trial.ticket, plan.PacketOffset(shot.packet), proof.HoistInput());
				proof.target = nullptr;
				++trial.output.commands[static_cast<std::size_t>(result.status)];
				trial.output.totals.hoistDraws += result.hoisted && result.issued;
				if (result.restoreFailed)
					++trial.output.totals.restoreFailures;
				return { result.issued, !result.restoreFailed,
					result.status == CommandStatus::Issued && result.hoisted == trial.Settings().hoist };
			}
		};

		[[nodiscard]] utility_oracle::FullTarget::Extent FullExtent(const Binding& binding) noexcept
		{
			ComPtr<ID3D11Resource> resource;
			ComPtr<ID3D11Texture2D> texture;
			if (!binding.depth)
				return {};
			binding.depth->GetResource(resource.GetAddressOf());
			if (!resource || FAILED(resource.As(&texture)))
				return {};
			D3D11_TEXTURE2D_DESC desc{};
			texture->GetDesc(&desc);
			return { desc.Width, desc.Height };
		}

		bool Compare(Authority& proof, const Owners::PrivateDepthKey& key, Word packet,
			PacketBridge::Collection::Draws draws, PacketBridge::Collection::Proofs pins, Word indices) noexcept
		{
			auto& trial = proof.trial;
			auto& report = trial.output;
			const auto& plan = trial.reader.OutputData();
			if (!trial.prepared || !trial.page || !trial.page->PreparedArguments(trial.ticket) ||
			    !trial.pageIndependent || trial.page->Selected().constants.flags ||
			    proof.camera != trial.selectedCamera || pins.size() != draws.size() || draws.size() > kPrivatePacket.owners ||
			    indices > kPrivatePacket.indices || packet >= plan.size.packets || plan.packets[packet].capacity != indices ||
			    !trial.upload->MatchesPacket(plan, packet, draws))
				return false;
			Shot shot{ proof, key, draws, pins, packet, {} };
			if (!shot.Current() || !shot.AllMembers() || !SameLive(proof, draws.back(), key))
				return false;
			std::array<Parity::CropOwner, kPrivatePacket.owners> owners{};
			for (Word i = 0; i < draws.size(); ++i) {
				owners[i] = { pins[i].source.get(), &draws[i].world };
				const auto& binding = pins[i].binding;
				shot.replay[i] = { binding.layout.Get(), binding.vertex.Get(), binding.index.Get(),
					binding.stride, binding.count, draws[i].world };
			}
			const auto& config = trial.Settings();
			auto& totals = report.totals;
			const Measure measure(totals.cpuSubmitTicks);
			const Word cursor = (config.cursor + static_cast<Word>(totals.privatePairs)) % utility_oracle::kCursorCount;
			Parity::Ticket request{ config.id, trial.serial, trial.depthEpoch, trial.serial,
				256, cursor, kPrivatePacket.indices };
			const bool full = PacketFullTargetRequested();
			if (full) {
				if (!trial.fullTargetCadence.Claim(trial.serial))
					return false;
				++report.packet.fullAttempts;
				request.fullTarget = FullExtent(proof.binding);
				if (!request.fullTarget.Valid()) {
					++report.packet.fullExtentDenied;
					return false;
				}
				request.readbackPresents = utility_oracle::FullTarget::kReadbackPresents;
			}
			auto* context = trial.resources->context.Get();
			if (!trial.oracle.Arm(context, request)) {
				report.parity = trial.oracle.Status();
				if (full && report.parity.reason == Parity::Reason::FramePressure) {
					++report.packet.fullPressureDenied;
					return false;
				}
				trial.Abort("packetComparisonAllocation");
				return false;
			}
			const Parity::Lease lease{
				trial.serial, trial.depthEpoch, proof.binding.vs.Get(), proof.binding.depth.Get(), proof.original,
				Shot::Recheck, &shot
			};
			const ScratchScope scratch(trial.privateState);
			Parity::ProjectionWords view{};
			const bool focus = !full && !key.cameraFirst && UtilityFrame::ReadProjection(
				context, proof.binding.frame.Get(), key.cameraEpoch, view);
			const Parity::PacketCrop crop{ std::span<const Parity::CropOwner>(owners.data(), draws.size()), view };
			const auto timing = PassTiming::Begin(full ? "FramePipelineGPU::PrivatePacketFull" : "FramePipelineGPU::PrivatePacketCrop", true);
			const bool queued = trial.oracle.TryComparePacket(context, proof.binding.count, lease,
				{ Shot::Reference, &shot, Shot::Candidate, &shot, static_cast<UINT>(draws.size()), indices, true,
					focus ? &crop : nullptr });
			if (queued)
				PassTiming::End(timing);
			report.parity = trial.oracle.Status();
			totals.referenceDraws += report.parity.privateNativeDraws;
			const auto reason = report.parity.reason;
			const bool authority = shot.Current();
			if (reason == Parity::Reason::RestoreMismatch || totals.restoreFailures ||
			    (authority && !SameLive(proof, draws.back(), key))) {
				if (!totals.restoreFailures)
					++totals.restoreFailures;
				trial.Abort("packetComparisonRestore");
				return false;
			}
			if (reason == Parity::Reason::RestoreRecovered || !authority) {
				trial.Abort("packetComparisonAuthority");
				return false;
			}
			if (!queued) {
				if (full && reason == Parity::Reason::FramePressure)
					++report.packet.fullPressureDenied;
				if (report.parity.privateDraws || report.parity.phase == Parity::Phase::Failed)
					trial.Abort("packetComparisonSubmission");
				trial.oracle.Cancel();
				return false;
			}
			++totals.privatePairs;
			if (!full) {
				if (report.parity.region.focused)
					++totals.projectedCrops;
				else
					++totals.fallbackCrops;
			}
			report.packet.pendingFull = request.fullTarget;
			report.packet.pendingOwners = static_cast<Word>(draws.size());
			report.packet.pendingIndices = indices;
			trial.pendingParity = trial.submitted = true;
			trial.paritySeek = trial.eligibleIndex;
			return true;
		}
	}

	bool VerifyPacket(Authority& proof, const RenderProxy& draw, Word actualOrdinal) noexcept
	{
		auto& trial = proof.trial;
		auto& bridge = trial.packetBridge;
		auto& counts = trial.output.packet;
		const auto& plan = trial.reader.OutputData();
		const auto reject = [&]() noexcept {
			bridge.Reset();
			++counts.rejected;
			return false;
		};
		if (PacketFullTargetRequested() && (trial.Settings().hoist || !trial.fullTargetCadence.Available(trial.serial)))
			return reject();
		if (!trial.resources->packetReplay || !draw.bucket || !actualOrdinal || proof.index >= plan.size.instances ||
		    !proof.Current(Authority::Capability::Replay))
			return reject();
		const Word packet = plan.packetFor[proof.index];
		if (packet >= plan.size.packets)
			return reject();
		const auto& range = plan.packets[packet];
		if (range.count < 2 || range.count > kPrivatePacket.owners || range.capacity > kPrivatePacket.indices ||
		    proof.index < range.first || proof.index - range.first >= range.count)
			return reject();
		const Word lane = proof.index - range.first;
		if ((!lane && trial.eligibleIndex++ < trial.paritySeek) ||
		    (lane && bridge.Expected(draw, actualOrdinal) != proof.index))
			return reject();
		const auto reason = utility_oracle::Inspect(proof.record.context, proof.binding.vs.Get(),
			proof.binding.depth.Get(), proof.binding.count);
		if (reason != Parity::Reason::None) {
			++trial.output.rejected[static_cast<std::size_t>(reason)];
			return reject();
		}
		RasterState raster;
		const auto key = LiveKey(proof, draw, raster);
		if (!key.Valid() || !proof.Current(Authority::Capability::Replay))
			return reject();

		// Once the stock command has issued every return consumes this owner.
		// In particular no failure in page preparation or private replay causes a second stock draw.
		proof.original(proof.record.context, proof.binding.count, 0, 0);
		++trial.output.totals.original;
		if (!proof.Current(Authority::Capability::Replay)) {
			reject();
			return true;
		}
		const auto state = bridge.collection.Observe(key,
			{ draw, proof.record.receipt, actualOrdinal, packet, range.count, lane, proof.index, proof.binding.count, true },
			{ proof.binding, proof.source, proof.witness, std::move(raster.raster), std::move(raster.depth), std::move(raster.blend) },
			kPrivatePacket.indices);
		if (state == Owners::PrivateCollect::Rejected) {
			reject();
			return true;
		}
		++counts.recorded;
		if (state == Owners::PrivateCollect::Recorded) {
			bridge.next = proof.index + 1;
			bridge.ordinal = draw.ordinal;
			bridge.nativeOrdinal = actualOrdinal;
			bridge.bucket = draw.bucket;
			return true;
		}
		bridge.next = kMissing;
		++counts.complete;
		try {
			if (!trial.prepared && (trial.attempted || !proof.Prepare(draw))) {
				reject();
				return true;
			}
			if (!proof.Current(Authority::Capability::Replay)) {
				reject();
				return true;
			}
			RasterState finalRaster;
			const auto live = LiveKey(proof, draw, finalRaster);
			if (!bridge.collection.Compare(live, [&](Word ready, auto draws, auto pins, Word indices) noexcept {
				    return Compare(proof, live, ready, draws, pins, indices);
			    }))
				++counts.comparisonRejected;
		} catch (...) {
			trial.Abort("packetPrepareException");
		}
		bridge.Reset();
		return true;
	}
}
