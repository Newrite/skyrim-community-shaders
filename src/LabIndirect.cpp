#include "LabIndirect.h"
#include "LabPreSubmit.h"
#include "LabResident.h"
#include "LodSegments.h"
#include <RE/B/BSSubIndexTriShape.h>
#include "Globals.h"
#include "State.h"

#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <mutex>
#include <string_view>
#include <utility>
#include <vector>
#include <new>

#pragma comment(lib, "d3dcompiler.lib")

namespace Util
{
	void SetResourceName(ID3D11DeviceChild*, const char*, ...);
}

namespace LabIndirect
{
	namespace
	{
		using Microsoft::WRL::ComPtr;

		constexpr uint32_t MaxSlots = 4096;
		constexpr uint32_t TableSize = MaxSlots * 2;
		constexpr uint32_t MaxProbes = 32;
		constexpr UINT ArgumentBytes = sizeof(D3D11_DRAW_INDEXED_INSTANCED_INDIRECT_ARGS);
		static_assert(ArgumentBytes == 20 && std::has_single_bit(TableSize));

		enum class Mode : uint8_t { Off, Audit, On, Span, Compact, Verify, Early };

		enum class Count : uint8_t
		{
			Frames,
			Confirmed,
			InvalidConfirmation,
			Ambiguous,
			Scope,
			ScopeBeforeConfirmation,
			ScopeDuplicate,
			ScopeMissingTarget,
			LateConfirmation,
			TagSeen,
			TagUnconfirmed,
			TagUnsupported,
			Tagged,
			CancelledTag,
			DrawRangeRejected,
			DrawBindingRejected,
			DrawTargetRejected,
			DrawStale,
			Eligible,
			Indirect,
			Triangles,
			ArgumentUpdates,
			DeviceFailures,
			LightingVisits,
			NamedWrongShader,
			EarlyVisited,
			EarlyMatched,
			EarlyAvailable,
			EarlyHidden,
			EarlyLevel,
			EarlyTechnique,
			EarlyState,
			EarlyTarget,
			EarlyRejected,
			EarlyEligible,
			EarlyWitnessed,
			EarlyMismatch,
			EarlySkipped,
			EarlyTriangles,
			EarlyLevel4,
			EarlyLevel4Triangles,
			Size
		};

		constexpr std::array names{
			"frames", "confirmed", "invalidConfirmation", "ambiguous", "scope", "scopeBeforeConfirmation", "scopeDuplicate", "scopeMissingTarget", "lateConfirmation",
			"tagSeen", "tagUnconfirmed", "tagUnsupported", "tagged", "cancelledTag",
			"drawRangeRejected", "drawBindingRejected", "drawTargetRejected", "drawStale", "eligible",
			"indirect", "triangles", "argumentUpdates", "deviceFailures", "lightingVisits", "namedWrongShader",
			"earlyVisited", "earlyMatched", "earlyAvailable", "earlyHidden", "earlyLevel", "earlyTechnique", "earlyState", "earlyTarget",
			"earlyRejected", "earlyEligible", "earlyWitnessed", "earlyMismatch", "earlySkipped", "earlyTriangles",
			"earlyLevel4", "earlyLevel4Triangles"
		};
		static_assert(names.size() == static_cast<size_t>(Count::Size));

		struct Packet
		{
			uint64_t epoch = 0;
			const RE::BSGeometry* geometry = nullptr;
			uint32_t slot = 0;
			uint32_t indexCount = 0;
			bool ambiguous = false;
			uint32_t eligibleDraws = 0;
		};

		struct Tag
		{
			uint64_t epoch = 0;
			ID3D11Buffer* vertex = nullptr;
			ID3D11Buffer* index = nullptr;
			uint32_t slot = 0;
			uint32_t indexCount = 0;
			uint32_t stride = 0;
		};

		struct Trial
		{
			Mode mode = Mode::Off;
			uint32_t remaining = 0;
			uint32_t requested = 0;
			uint64_t id = 0;
			const char* status = "disabled";
			bool collectPackets = false;
			bool samples = false;
		};

		// Diagnostic only. Verify never omits a draw. Count samples passing
		// depth/stencil on the native draw, including known visible controls.
		// Only the render thread manages query lifetimes. Results from older
		// trials are discarded, and the final twelve frames only drain the ring.
		struct RasterAudit
		{
			struct Item
			{
				ComPtr<ID3D11Query> query;
				uint64_t trialId{};
				uint32_t slot{};
				bool proposed{};
			};
			std::array<Item, 2048> ring;
			uint32_t head{}, size{}, controls{}, rejected{}, hits{}, controlHits{}, errors{}, dropped{}, pending{};
			uint32_t firstSlot{ ~0u };
			uint64_t firstSamples{}, samples{}, controlSamples{};

			void Reset() noexcept
			{
				controls = rejected = hits = controlHits = errors = dropped = pending = 0;
				firstSlot = ~0u;
				firstSamples = samples = controlSamples = 0;
			}

			void Drain(ID3D11DeviceContext* context, uint64_t id) noexcept
			{
				while (size) {
					auto& item = ring[head];
					UINT64 count = 0;
					const auto hr = context->GetData(item.query.Get(), &count, sizeof(count), D3D11_ASYNC_GETDATA_DONOTFLUSH);
					if (hr == S_FALSE)
						return;
					if (item.trialId == id) {
						--pending;
						if (hr != S_OK) {
							++errors;
						} else if (item.proposed) {
							++rejected;
							samples += count;
							if (count) {
								if (!hits) {
									firstSamples = count;
									firstSlot = item.slot;
								}
								++hits;
							}
						} else {
							++controls;
							controlSamples += count;
							controlHits += count != 0;
						}
					}
					--size;
					head = (head + 1) % static_cast<uint32_t>(ring.size());
				}
			}

			void Issue(ID3D11DeviceContext* context, uint64_t id, uint32_t slot, bool proposed) noexcept
			{
				if (errors || !context || closingQuery)
					return;
				if (size == ring.size()) {
					++dropped;
					return;
				}
				auto& item = ring[(head + size) % ring.size()];
				if (!item.query) {
					ComPtr<ID3D11Device> device;
					context->GetDevice(&device);
					constexpr D3D11_QUERY_DESC desc{ D3D11_QUERY_OCCLUSION, 0 };
					if (FAILED(device->CreateQuery(&desc, &item.query))) {
						++errors;
						return;
					}
				}
				++size;
				++pending;
				item.proposed = proposed;
				item.slot = slot;
				item.trialId = id;
				closingQuery = item.query.Get();
				context->Begin(closingQuery);
			}

			nlohmann::json Report() const
			{
				return { { "pending", pending }, { "errors", errors }, { "dropped", dropped },
					{ "proposed", rejected }, { "samples", samples }, { "nonzero", hits },
					{ "firstSlot", firstSlot }, { "firstSamples", firstSamples },
					{ "controls", controls }, { "controlHits", controlHits }, { "controlSamples", controlSamples } };
			}
		};
		RasterAudit raster;

		struct ArgumentBuffer
		{
			ComPtr<ID3D11Device> device;
			ComPtr<ID3D11Buffer> buffer;
			std::array<uint32_t, MaxSlots> counts{};
		};

		std::mutex mutex;
		Trial trial;
		std::atomic<Mode> activeMode{ Mode::Off };
		std::atomic_bool requested{ false };
		std::atomic<uint64_t> epoch{ 0 };
		std::array<std::atomic<uint64_t>, names.size()> metrics{};
		std::array<Packet, TableSize> confirmedPackets{};
		std::array<Packet, MaxSlots> bySlot{};
		uint64_t confirmedEpoch = 0, sealedEpoch = 0;
		ArgumentBuffer arguments;  // Immediate-context thread only.
		ResidentScene resident;

		thread_local ID3D11DeviceContext* opaqueContext = nullptr;
		thread_local ID3D11Resource* opaqueDepth = nullptr;
		thread_local uint64_t opaqueEpoch = 0;
		thread_local std::shared_ptr<const NativeBindings> nativeScope;
		thread_local ComPtr<ID3D11DepthStencilView> checkedDepth;
		thread_local std::array<uint64_t, names.size()> localMetrics{};
		thread_local uint64_t scopeTrial{};
		struct EarlyView
		{
			HiddenMask hidden;
			D3D11_VIEWPORT viewport{};
			uint32_t matched{}, depth{}, slot{}, witnesses{};
			bool available{}, testing{};
		};
		thread_local EarlyView early;
		thread_local Tag tag;

		void Inc(Count count, uint64_t value = 1) noexcept
		{
			if (opaqueContext) {
				localMetrics[static_cast<size_t>(count)] += value;
				return;
			}
			metrics[static_cast<size_t>(count)].fetch_add(value, std::memory_order_relaxed);
		}

		const char* Name(Mode mode) noexcept
		{
			switch (mode) {
			case Mode::Audit: return "audit";
			case Mode::On: return "on";
			case Mode::Span: return "span";
			case Mode::Compact: return "compact";
			case Mode::Verify: return "verify";
			case Mode::Early: return "early";
			default: return "off";
			}
		}

		Packet* Find(const RE::BSGeometry* geometry, uint64_t current, bool insert) noexcept
		{
			const auto key = reinterpret_cast<uintptr_t>(geometry);
			const auto hash = ((key >> 4) ^ (key >> 17)) & (TableSize - 1);
			for (uint32_t probe = 0; probe < MaxProbes; ++probe) {
				auto& entry = confirmedPackets[(hash + probe) & (TableSize - 1)];
				if (entry.epoch != current)
					return insert ? &entry : nullptr;
				if (entry.geometry == geometry)
					return &entry;
			}
			return nullptr;
		}

		void Stop(const char* reason) noexcept
		{
			trial.mode = Mode::Off;
			trial.remaining = 0;
			trial.status = reason;
			activeMode.store(Mode::Off);
			requested.store(false);
			epoch.fetch_add(1);
		}

		bool ReadyArguments(ID3D11DeviceContext* context) noexcept
		{
			ComPtr<ID3D11Device> device;
			context->GetDevice(&device);
			if (device.Get() == arguments.device.Get())
				return static_cast<bool>(arguments.buffer);

			arguments = {};
			if (!device || device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0)
				return false;

			const D3D11_BUFFER_DESC desc{ MaxSlots * ArgumentBytes, D3D11_USAGE_DEFAULT, 0, 0,
				D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS, 0 };
			if (FAILED(device->CreateBuffer(&desc, nullptr, &arguments.buffer)))
				return false;

			arguments.device = std::move(device);
			Util::SetResourceName(arguments.buffer.Get(), "LabIndirect::Packet arguments");
			return true;
		}
	}

	uint64_t BeginPacketAudit() noexcept
	{
		std::scoped_lock lock(mutex);
		if (REL::Module::get().version() != SKSE::RUNTIME_SSE_1_5_97 || requested.load())
			return 0;
		for (auto& metric : metrics)
			metric.store(0, std::memory_order_relaxed);
		trial = { Mode::Audit, 120, 120, trial.id + 1, "queued", true };
		requested.store(true);
		return trial.id;
	}

	uint64_t PacketAuditEpoch(uint64_t id) noexcept
	{
		std::scoped_lock lock(mutex);
		return id && trial.collectPackets && trial.id == id && activeMode.load() == Mode::Audit ? CurrentEpoch() : 0;
	}

	bool SnapshotPacketAudit(uint64_t id, uint64_t frame, std::span<uint32_t> submitted) noexcept
	{
		std::scoped_lock lock(mutex);
		if (!frame || !id || trial.id != id || !trial.collectPackets || activeMode.load() != Mode::Audit ||
			CurrentEpoch() != frame || sealedEpoch != frame || submitted.empty() || submitted.size() > bySlot.size())
			return false;
		for (size_t i = 0; i < bySlot.size(); ++i) {
			const auto& packet = bySlot[i];
			if (packet.epoch != frame || !packet.eligibleDraws)
				continue;
			if (i >= submitted.size() || packet.ambiguous || packet.eligibleDraws != 1)
				return false;
			submitted[i] = packet.indexCount;
		}
		return true;
	}

	void EndPacketAudit(uint64_t id) noexcept
	{
		std::scoped_lock lock(mutex);
		if (id && trial.collectPackets && trial.id == id && requested.load())
			Stop("complete");
	}

	void BeginFrame() noexcept
	{
		if (!requested.load(std::memory_order_acquire))
			return;

		std::scoped_lock lock(mutex);
		if (!requested.load())
			return;
		if (trial.remaining == 0) {
			Stop("complete");
			return;
		}
		epoch.fetch_add(1);
		activeMode.store(trial.mode);
		trial.status = "active";
		--trial.remaining;
		Inc(Count::Frames);
	}

	uint64_t CurrentEpoch() noexcept
	{
		return activeMode.load(std::memory_order_acquire) == Mode::Off ? 0 : epoch.load(std::memory_order_acquire);
	}

	void InvalidateScene() noexcept
	{
		std::scoped_lock lock(mutex);
		epoch.fetch_add(1);
		resident.Clear();
	}

	void PublishResident(std::vector<ResidentPacket>&& packets, bool nativeBuffers)
	{
		std::scoped_lock lock(mutex);
		resident.Publish(std::move(packets), nativeBuffers);
	}

	bool WantsPrepass() noexcept
	{
		const auto mode = activeMode.load(std::memory_order_acquire);
		return mode == Mode::Span || mode == Mode::Compact || mode == Mode::Verify || mode == Mode::Early;
	}

	void PrepareVisibility(ID3D11DeviceContext* context, const LabCulling::Frame& frame,
		ID3D11ShaderResourceView* depth, const char* unavailable) noexcept
	{
		std::scoped_lock lock(mutex);
		const auto token = CurrentEpoch();
		if (!WantsPrepass() || !token || token == sealedEpoch)
			return;
		const auto mode = activeMode.load() == Mode::Compact ? IndexMode::Compact : IndexMode::NativeSpan;
		resident.Prepare(context, frame, depth, unavailable, token, bySlot, mode);
	}

	void ConfirmFullPacket(uint64_t frame, int lodMode, uint32_t slot, const RE::BSGeometry* geometry,
		uint64_t seenMask, uint64_t fullMask, uint32_t sourceIndexCount) noexcept
	{
		if (frame == 0 || !CurrentEpoch())
			return;
		std::scoped_lock lock(mutex);
		if (frame != CurrentEpoch())
			return;
		if ((lodMode != 4 && lodMode != 5) || !geometry || slot >= MaxSlots || std::popcount(fullMask) < 2 || seenMask != fullMask || (fullMask & (fullMask + 1)) != 0 ||
			sourceIndexCount == 0 || sourceIndexCount % 3 != 0 || sourceIndexCount > 65535u * 3u) {
			Inc(Count::InvalidConfirmation);
			return;
		}

		auto* entry = Find(geometry, frame, true);
		auto& slotEntry = bySlot[slot];
		if (!entry || entry->epoch == frame || slotEntry.epoch == frame) {
			if (entry && entry->epoch == frame) {
				entry->ambiguous = true;
				bySlot[entry->slot].ambiguous = true;
			}
			if (slotEntry.epoch == frame) {
				slotEntry.ambiguous = true;
				if (auto* previous = Find(slotEntry.geometry, frame, false))
					previous->ambiguous = true;
				if (entry && entry->epoch != frame)
					*entry = { frame, geometry, slot, sourceIndexCount, true };
			}
			Inc(Count::Ambiguous);
			return;
		}
		if (sealedEpoch == frame) {
			Inc(Count::LateConfirmation);
			return;
		}
		*entry = { frame, geometry, slot, sourceIndexCount };
		slotEntry = *entry;
		confirmedEpoch = frame;
		Inc(Count::Confirmed);
	}

	OpaqueScope::OpaqueScope(ID3D11DeviceContext* context) noexcept
	{
		const auto frame = CurrentEpoch();
		if (!frame || !context || opaqueContext || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
			return;

		Inc(Count::Scope);
		{
			std::scoped_lock lock(mutex);
			if (frame != CurrentEpoch() || (!resident.Native() && confirmedEpoch != frame)) {
				Inc(Count::ScopeBeforeConfirmation);
				return;
			}
			if (sealedEpoch == frame) {
				Inc(Count::ScopeDuplicate);
				return;
			}
			sealedEpoch = frame;
		}
		if (!globals::game::renderer) {
			Inc(Count::ScopeMissingTarget);
			return;
		}
		const auto& mainDepth = globals::game::renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
		opaqueDepth = REX::W32::AsReal(mainDepth.texture);
		if (!opaqueDepth) {
			Inc(Count::ScopeMissingTarget);
			return;
		}
		{
			std::scoped_lock lock(mutex);
			if (frame != CurrentEpoch() || (!resident.Native() && confirmedEpoch != frame))
				return;
			nativeScope = resident.Bindings();
			scopeTrial = trial.id;
			if (trial.samples)
				raster.Drain(context, scopeTrial);
		}
		localMetrics.fill(0);
		opaqueContext = context;
		opaqueEpoch = frame;
		const auto mode = activeMode.load();
		preSubmitActive = nativeScope && (mode == Mode::Verify || mode == Mode::Early);
		if (preSubmitActive)
			early = {};
		tag = {};
		entered_ = true;
	}

	OpaqueScope::~OpaqueScope()
	{
		if (entered_) {
			preSubmitActive = false;
			tag = {};
			opaqueEpoch = 0;
			opaqueContext = nullptr;
			opaqueDepth = nullptr;
			nativeScope.reset();
			checkedDepth.Reset();
			std::scoped_lock lock(mutex);
			if (trial.id == scopeTrial) {
				for (size_t i = 0; i < localMetrics.size(); ++i)
					if (localMetrics[i])
						metrics[i].fetch_add(localMetrics[i], std::memory_order_relaxed);
			}
		}
	}

	bool Busy() noexcept
	{
		return requested.load(std::memory_order_acquire);
	}

	bool Active() noexcept
	{
		return activeMode.load(std::memory_order_acquire) != Mode::Off;
	}

	bool ObserveDraws() noexcept
	{
		const auto mode = activeMode.load(std::memory_order_acquire);
		return mode != Mode::Off && mode != Mode::Early;
	}

	bool MayTag() noexcept
	{
		return opaqueContext && opaqueEpoch == CurrentEpoch();
	}

	void CancelTag() noexcept
	{
		if (tag.epoch) {
			tag = {};
			Inc(Count::CancelledTag);
		}
	}

	// Level four may contain up to sixteen independently toggled sections.
	// An unbroken source stream and one full output range are both required.
	static bool OneFullDraw(RE::BSGeometry& geometry, uint32_t indices) noexcept
	{
		const auto* shape = geometry.AsSubIndexTriShape();
		if (!shape || !indices || indices % 3)
			return false;
		const auto& data = shape->GetSubIndexedTrishapeRuntimeData();
		const auto* segments = data.segmentData;
		const auto count = data.numSegments;
		const auto single = data.nonSegmented;
		if (!segments || !count || count > LodSegments::maxSegments || data.unk170)
			return false;
		LodSegments::Layout layout;
		layout.count = count;
		layout.triangles = indices / 3;
		std::array<LodSegments::Record, LodSegments::maxSegments> records;
		for (uint32_t i = 0; i < count; ++i) {
			const auto& seg = segments[i];
			layout.ranges[i] = { seg.index, seg.unkTriCount };
			records[i] = { seg.index, seg.unkTriCount, seg.numTris, seg.unkFlags, seg.flags };
		}
		return data.segmentData == segments && data.numSegments == count && data.nonSegmented == single &&
		       LodSegments::Read(layout, { records.data(), count }, data.unk170, single).result == LodSegments::Result::Full;
	}

	bool BeforeSetup(RE::BSRenderPass* pass, uint32_t technique) noexcept
	{
		// LLF N=2 only, after the particle light decision. Verify observes the
		// eventual full indexed draw. Early returns only for a completely
		// hidden shape from this frame, before shader setup or state changes.
		if (++early.depth != 1)
			return false;
		early.testing = false;
		if (!pass || !pass->geometry || !pass->shader || !nativeScope || !MayTag())
			return false;
		Inc(Count::EarlyVisited);
		auto* geometry = pass->geometry;
		const auto* name = geometry->name.c_str();
		if (!name || name[0] != 'o' || name[1] != 'b' || name[2] != 'j')
			return false;
		uint32_t slot = 0, count = 0;
		if (!nativeScope->Lookup(geometry, slot, count))
			return false;
		Inc(Count::EarlyMatched);
		if (!early.available && !(early.matched++ % 16)) {
			std::scoped_lock lock(mutex);
			if (opaqueEpoch == CurrentEpoch() && nativeScope == resident.Bindings())
				early.available = resident.TryReadHidden(opaqueContext, opaqueEpoch, early.hidden, early.viewport);
		}
		if (!early.available)
			return false;
		Inc(Count::EarlyAvailable);
		if (!early.hidden[slot])
			return false;
		Inc(Count::EarlyHidden);
		auto* shape = geometry->AsTriShape();
		const auto& data = geometry->GetGeometryRuntimeData();
		const auto* prop = data.shaderProperty.get();
		const auto desc = std::bit_cast<uint64_t>(data.vertexDesc);
		const bool level4 = geometry->world.scale == 4.f;
		if (level4 ? !OneFullDraw(*geometry, count) : geometry->world.scale != 8.f && geometry->world.scale != 16.f) {
			Inc(Count::EarlyLevel);
			return false;
		}
		if (pass->passEnum != technique || !IsObjectTechnique(technique)) {
			Inc(Count::EarlyTechnique);
			return false;
		}
		if (pass->shader->shaderType.get() != RE::BSShader::Type::Lighting ||
		    !shape || data.skinInstance || (data.alphaProperty && data.alphaProperty->GetAlphaBlending()) ||
		    !prop || prop != pass->shaderProperty || !prop->material ||
		    prop->material->GetType() != RE::BSShaderMaterial::Type::kLighting ||
		    (desc != 0x3B00007650408ull && desc != 0x1B00000650407ull) ||
		    static_cast<uint32_t>(shape->GetTrishapeRuntimeData().triangleCount) * 3 != count) {
			Inc(Count::EarlyRejected);
			return false;
		}
		const auto& state = globals::game::shadowState->GetRuntimeData();
		if (!globals::state->inWorld || state.depthStencil != RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN ||
		    (globals::state->permutationData.ExtraShaderDescriptor & static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections))) {
			Inc(Count::EarlyState);
			return false;
		}
		D3D11_VIEWPORT viewport{};
		UINT num = 1;
		opaqueContext->RSGetViewports(&num, &viewport);
		ComPtr<ID3D11DepthStencilView> depth;
		opaqueContext->OMGetRenderTargets(0, nullptr, &depth);
		if (!depth || num != 1 || std::memcmp(&viewport, &early.viewport, sizeof(viewport))) {
			Inc(Count::EarlyTarget);
			return false;
		}
		if (depth.Get() != checkedDepth.Get()) {
			ComPtr<ID3D11Resource> target;
			depth->GetResource(&target);
			if (target.Get() != opaqueDepth) {
				Inc(Count::EarlyTarget);
				return false;
			}
			checkedDepth = std::move(depth);
		}
		std::scoped_lock lock(mutex);
		if (opaqueEpoch != CurrentEpoch() || nativeScope != resident.Bindings())
			return false;
		Inc(Count::EarlyEligible);
		Inc(Count::EarlyTriangles, count / 3);
		if (level4) {
			Inc(Count::EarlyLevel4);
			Inc(Count::EarlyLevel4Triangles, count / 3);
		}
		if (activeMode.load() == Mode::Early) {
			Inc(Count::EarlySkipped);
			--early.depth;
			return true;
		}
		early.slot = slot;
		early.witnesses = 0;
		early.testing = true;
		return false;
	}

	void AfterSetup() noexcept
	{
		if (early.depth == 1 && early.testing) {
			Inc(early.witnesses == 1 ? Count::EarlyWitnessed : Count::EarlyMismatch);
			early.testing = false;
		}
		if (early.depth)
			--early.depth;
	}

	void TagLighting(const RE::BSRenderPass* pass) noexcept
	{
		if (!opaqueContext)
			return;
		tag = {};
		if (!MayTag() || !pass || !pass->geometry || !pass->shader)
			return;
		Inc(Count::LightingVisits);
		auto* geometry = pass->geometry;
		const auto* name = geometry->name.c_str();
		if (!name || (nativeScope ? name[0] != 'o' || name[1] != 'b' || name[2] != 'j' : !std::string_view(name).starts_with("cslod_")))
			return;
		if (pass->shader->shaderType.get() != RE::BSShader::Type::Lighting) {
			Inc(Count::NamedWrongShader);
			return;
		}
		Inc(Count::TagSeen);

		Packet candidate;
		if (nativeScope) {
			if (!nativeScope->Lookup(geometry, candidate.slot, candidate.indexCount)) {
				Inc(Count::TagUnconfirmed);
				return;
			}
			candidate.epoch = opaqueEpoch;
			candidate.geometry = geometry;
			Inc(Count::Confirmed);
		} else {
			std::scoped_lock lock(mutex);
			const auto* entry = Find(geometry, opaqueEpoch, false);
			if (opaqueEpoch != CurrentEpoch() || !entry || entry->ambiguous || bySlot[entry->slot].ambiguous) {
				Inc(Count::TagUnconfirmed);
				return;
			}
			candidate = *entry;
		}

		const auto& data = geometry->GetGeometryRuntimeData();
		auto* shape = geometry->AsTriShape();
		const auto* renderer = data.rendererData;
		const auto* property = data.shaderProperty.get();
		const auto desc = std::bit_cast<uint64_t>(data.vertexDesc);
		const auto stride = static_cast<uint32_t>(desc & 15u) * 4;
		const auto* alpha = data.alphaProperty.get();
		if (!shape || !renderer || !renderer->vertexBuffer || !renderer->indexBuffer ||
			(alpha && alpha->GetAlphaBlending()) ||
			data.skinInstance || property != pass->shaderProperty || !property || !property->material ||
			property->material->GetType() != RE::BSShaderMaterial::Type::kLighting ||
			(desc != 0x3B00007650408ull && desc != 0x1B00000650407ull) ||
			static_cast<uint32_t>(shape->GetTrishapeRuntimeData().triangleCount) * 3 != candidate.indexCount) {
			Inc(Count::TagUnsupported);
			return;
		}

		tag = { candidate.epoch, REX::W32::AsReal(renderer->vertexBuffer), REX::W32::AsReal(renderer->indexBuffer),
			candidate.slot, candidate.indexCount, stride };
		Inc(Count::Tagged);
	}

	bool TryDraw(ID3D11DeviceContext* context, uint32_t count, uint32_t first, int32_t base) noexcept
	{
		if (!tag.epoch)
			return false;
		const auto expected = tag;
		tag = {};
		if (context != opaqueContext || expected.epoch != CurrentEpoch()) {
			Inc(Count::DrawStale);
			return false;
		}
		if (count != expected.indexCount || first != 0 || base != 0) {
			Inc(Count::DrawRangeRejected);
			return false;
		}

		ComPtr<ID3D11Buffer> vertex, index;
		UINT stride = 0, vertexOffset = 0, indexOffset = 0;
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
		ComPtr<ID3D11InputLayout> layout;
		context->IAGetVertexBuffers(0, 1, &vertex, &stride, &vertexOffset);
		// Native span and compact check the same published R16 buffer at
		// TryDrawPrepared, immediately before submitting the indirect command.
		const auto operation = activeMode.load();
		const bool checkInAtlas = nativeScope && (operation == Mode::Span || operation == Mode::Compact);
		if (!checkInAtlas)
			context->IAGetIndexBuffer(&index, &format, &indexOffset);
		context->IAGetPrimitiveTopology(&topology);
		context->IAGetInputLayout(&layout);
		if (vertex.Get() != expected.vertex || stride != expected.stride || vertexOffset != 0 ||
			(!checkInAtlas && (index.Get() != expected.index || indexOffset != 0 || format != DXGI_FORMAT_R16_UINT)) ||
			topology != D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST || !layout) {
			Inc(Count::DrawBindingRejected);
			return false;
		}

		ComPtr<ID3D11DepthStencilView> depthView;
		context->OMGetRenderTargets(0, nullptr, &depthView);
		if (!depthView || depthView.Get() != checkedDepth.Get()) {
			ComPtr<ID3D11Resource> depthResource;
			if (depthView)
				depthView->GetResource(&depthResource);
			if (depthResource.Get() != opaqueDepth) {
				Inc(Count::DrawTargetRejected);
				return false;
			}
			checkedDepth = std::move(depthView);
		}

		// Commit under the same lock as disabling the experiment and scene invalidation.
		std::scoped_lock lock(mutex);
		auto& candidate = bySlot[expected.slot];
		if (expected.epoch != CurrentEpoch() || nativeScope != resident.Bindings() ||
			(!nativeScope && (expected.epoch != candidate.epoch || candidate.ambiguous))) {
			Inc(Count::DrawStale);
			return false;
		}
		Inc(Count::Eligible);
		if (operation == Mode::Verify) {
			const bool proposed = early.testing && early.depth == 1 && early.slot == expected.slot;
			if (proposed)
				++early.witnesses;
			if (trial.samples && trial.remaining >= 12 && early.available && early.depth == 1 &&
			    (proposed || !early.hidden[expected.slot]))
				raster.Issue(context, trial.id, expected.slot, proposed);
			return false;
		}
		if (operation == Mode::Span || operation == Mode::Compact) {
			if (!resident.Draw(context, expected.epoch, expected.slot, count)) {
				Inc(Count::DrawBindingRejected);
				return false;
			}
			Inc(Count::Indirect);
			Inc(Count::Triangles, count / 3);  // Authorized before GPU culling.
			return true;
		}
		if (trial.collectPackets && activeMode.load() == Mode::Audit) {
			if (nativeScope && candidate.epoch != expected.epoch)
				candidate = { expected.epoch, nullptr, expected.slot, expected.indexCount };
			++candidate.eligibleDraws;
		}
		if (activeMode.load() != Mode::On)
			return false;
		if (!ReadyArguments(context)) {
			Inc(Count::DeviceFailures);
			Stop("indirect argument buffer unavailable");
			return false;
		}

		const UINT offset = expected.slot * ArgumentBytes;
		if (arguments.counts[expected.slot] != count) {
			const D3D11_DRAW_INDEXED_INSTANCED_INDIRECT_ARGS draw{ count, 1, 0, 0, 0 };
			const D3D11_BOX range{ offset, 0, 0, offset + ArgumentBytes, 1, 1 };
			context->UpdateSubresource(arguments.buffer.Get(), 0, &range, &draw, 0, 0);
			arguments.counts[expected.slot] = count;
			Inc(Count::ArgumentUpdates);
		}
		context->DrawIndexedInstancedIndirect(arguments.buffer.Get(), offset);
		Inc(Count::Indirect);
		Inc(Count::Triangles, count / 3);
		return true;
	}

	nlohmann::json Control(const nlohmann::json& args)
	{
		const auto action = args.value("action", "status");
		std::scoped_lock lock(mutex);

		if (action == "off") {
			Stop("disabled");
		} else if (action == "on" || action == "audit" || action == "span" || action == "compact" ||
		           action == "verify" || action == "early") {
			if (REL::Module::get().version() != SKSE::RUNTIME_SSE_1_5_97)
				return { { "error", "Indirect trial requires Skyrim SE 1.5.97" } };
			if (requested.load())
				return { { "error", "An indirect trial is already active" } };
			const auto frames = args.value("frames", 8u);
			if (frames == 0 || frames > 2400)
				return { { "error", "frames must be in [1, 2400]" } };
			const bool preSubmit = action == "verify" || action == "early";
			const bool samples = args.value("raster", false);
			if (samples && (action != "verify" || frames < 32))
				return { { "error", "Raster checks require verify with at least 32 frames" } };
			if (preSubmit && (!resident.Native() || args.value("sample", false)))
				return { { "error", "Pre-submit requires native BTO metadata and no separate argument capture" } };
			for (auto& metric : metrics)
				metric.store(0, std::memory_order_relaxed);
			const Mode next = action == "verify" ? Mode::Verify : action == "early" ? Mode::Early :
			                  action == "span" ? Mode::Span : action == "compact" ? Mode::Compact :
			                  action == "on" ? Mode::On : Mode::Audit;
			resident.Start(args.value("sample", false), args.value("profile", false), preSubmit);
			raster.Reset();
			trial = { next, frames, frames, trial.id + 1, "queued", false, samples };
			requested.store(true);
		} else if (action != "status") {
			return { { "error", "Unknown indirect action" } };
		}

		auto stats = nlohmann::json::object();
		for (size_t i = 0; i < names.size(); ++i)
			stats[names[i]] = metrics[i].load(std::memory_order_relaxed);
		return { { "id", trial.id }, { "status", trial.status }, { "mode", Name(trial.mode) },
			{ "requestedFrames", trial.requested }, { "remainingFrames", trial.remaining },
			{ "raster", raster.Report() }, { "rasterRequested", trial.samples },
			{ "active", activeMode.load() != Mode::Off }, { "metrics", std::move(stats) }, { "visibility", resident.Report() } };
	}
}
