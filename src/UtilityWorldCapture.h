#pragma once

#include "Globals.h"
#include "FramePipeline/Pipeline.h"
#include "FramePipeline/SetupBufferFilter.h"
#include "State.h"
#include "UtilityWorldSequence.h"
#include "UtilityWorldEpoch.h"
#include "UtilityTrial/UtilityTrial.h"
#include "UtilityReachCounters.h"

#include <atomic>
#include <cstring>
#include <fstream>
#include <intrin.h>
#include <optional>
#include <sstream>
#include <string_view>
#include <utility>

namespace UtilityWorldCapture
{
	inline constexpr std::uintptr_t kDepth = 0x5B1BFA;
	inline constexpr std::uintptr_t kSetup = 0x130892F;
	inline constexpr std::uintptr_t kMap = 0x130ECE2;
	inline constexpr std::uintptr_t kPSMap = 0x130ED29;
	inline constexpr std::uintptr_t kAffineCall = 0x130EEFE;
	inline constexpr std::uintptr_t kAffine = 0x130EF03;
	inline constexpr std::uintptr_t kTransposeCall = 0x130EF1F;
	inline constexpr std::uintptr_t kTranspose = 0x130EF24;
	inline constexpr std::uintptr_t kUnmap = 0x130F925;
	inline constexpr std::uintptr_t kDraw = 0xD6C0BD;
	inline constexpr std::uintptr_t kTriShapeVtable = 0x1766FF8;
	inline constexpr std::uintptr_t kRendererContext = 0x3027EA0;
	inline constexpr std::uintptr_t kVSGeometryPool = 0x3027B20;
	inline constexpr unsigned kVSGeometryBuckets = 27;

	template <std::size_t N>
	inline bool At(std::uintptr_t rva, const std::array<unsigned char, N>& bytes) noexcept;

	struct Pending
	{
		std::array<std::uint32_t, 16> words{};
		std::array<std::uint32_t, 3> absolute{}, origin{};
		const RE::BSRenderPass* pass{};
		const RE::BSGeometry* geometry{};
		const void* rendererData{};
		const RE::BSGraphics::VertexShader* nativeVS{};
		ID3D11VertexShader* gpuVS{};
		ID3D11Buffer* worldBuffer{};
		ResourceLedger::Borrow worldWriter;
		ID3D11Buffer* vertexBuffer{};
		ID3D11Buffer* indexBuffer{};
		ID3D11DepthStencilView* expectedMainDSV{};
		ID3D11DeviceContext* context{};
		std::uint64_t depthEpoch{};
		std::uint64_t writeEpoch{};
		std::uint64_t receipt{};
		std::uint32_t rawTechnique{};
		std::uint32_t indexCount{};
		std::uint32_t worldBytes{};
	};

	inline std::atomic_bool installed{};
	inline std::atomic_uint64_t epoch{};
	inline std::uintptr_t image{};

	struct ThreadState
	{
		Sequence sequence;
		Pending pending;
		const RE::BSShader* shader{};
		const void* affineStack{};
		const void* mapReturnSlot{};
		std::uintptr_t mapped{};
		std::uint64_t mapEpoch{};
		std::uint64_t nextReceipt{};
		std::uint64_t takenReceipt{};
		ID3D11DeviceContext* context{};
		ID3D11DepthStencilView* dsv{};
		std::uint64_t depthEpoch{};
		unsigned depthNesting{};
		unsigned setupNesting{};
		const FramePipeline::SetupBufferFilter* setupFilter{};
		std::uint32_t setupNegative{}, setupNative{};
		std::uint32_t skippedSetups{};
	};
	inline thread_local ThreadState thread;
	inline ResourceLedger writers;
	inline std::array<const ID3D11Resource*, kVSGeometryBuckets + 1> writerPool;
	inline std::atomic_bool writerPoolSealed{};
	inline std::atomic<ID3D11DeviceContext*> writerContext{};
	inline std::atomic_uintptr_t mapHook{}, unmapHook{};

	inline void ClearMap() noexcept
	{
		thread.affineStack = nullptr;
		thread.mapReturnSlot = nullptr;
		thread.mapped = 0;
		thread.mapEpoch = 0;
	}

	inline void Expire() noexcept
	{
		thread.sequence.Reset();
		thread.takenReceipt = 0;
		if (thread.setupFilter)
			thread.setupNegative = thread.setupNative = 0;
		ClearMap();
	}


	inline bool Enabled() noexcept { return installed.load(std::memory_order_acquire); }

	inline bool RequestedAtStartup()
	{
		static const bool requested = REL::Module::get().version() == SKSE::RUNTIME_SSE_1_5_97 &&
			(FramePipeline::Requested() || bool(std::ifstream(R"(Data\SKSE\Plugins\CommunityShaders\UtilityWorldCapture.enable)")));
		return requested;
	}

	inline std::size_t Reserve()
	{
		return RequestedAtStartup() ? Reach::kTrampolineBytes : 0;
	}

	inline bool ReachRequested()
	{
		static const bool requested = bool(std::ifstream(R"(Data\SKSE\Plugins\CommunityShaders\UtilityWorldReach.enable)"));
		return requested;
	}

	inline std::atomic_uint reachOwner{};
	inline thread_local Reach::Counters reach;

	inline void Note(Reach::Event event) noexcept { reach.Hit(event); }


	inline bool PC(const void* pc, std::uintptr_t rva) noexcept
	{
		return reinterpret_cast<std::uintptr_t>(pc) == image + rva;
	}

	struct ReachWindow
	{
		bool entered{};
		explicit ReachWindow(const void* caller)
		{
			if (!Enabled() || !ReachRequested() || !globals::state || globals::state->IsMainOrLoadingMenuOpen())
				return;
			const auto tid = ::GetCurrentThreadId();
			unsigned empty{};
			reachOwner.compare_exchange_strong(empty, tid, std::memory_order_relaxed);
			if (reachOwner.load(std::memory_order_relaxed) != tid)
				return;
			entered = reach.Open();
			if (entered)
				Note(PC(caller, kDepth) ? Reach::Event::Outer : Reach::Event::WrongOuter);
		}
		~ReachWindow()
		{
			if (!entered || !reach.Close())
				return;
			std::ostringstream report;
			for (std::size_t i = 0; i < Reach::kNames.size(); ++i)
				report << ' ' << Reach::kNames[i] << '=' << reach.values[i];
			logger::info("[UtilityWorldReach] depthCalls={}{} rawSamplePresent={} rawSample={:X} modifiedSamplePresent={} modifiedSample={:X}",
				reach.completed, report.str(), reach.haveRawSample, reach.rawSample,
				reach.haveModifiedSample, reach.modifiedSample);
		}
	};

	inline bool ContextMatches(ID3D11DeviceContext* ctx) noexcept
	{
		return ctx && ctx == globals::d3d::context &&
			ctx == *reinterpret_cast<ID3D11DeviceContext* const*>(image + kRendererContext);
	}

	inline bool Reflected() noexcept
	{
		return globals::state && (globals::state->permutationData.ExtraShaderDescriptor &
			static_cast<std::uint32_t>(State::ExtraShaderDescriptors::IsReflections));
	}

	inline unsigned PoolBucket(const ID3D11Resource* resource) noexcept
	{
		if (!resource)
			return 0;
		auto* pool = reinterpret_cast<ID3D11Buffer* const*>(image + kVSGeometryPool);
		unsigned match{};
		for (unsigned n = 1; n <= kVSGeometryBuckets; ++n) {
			if (static_cast<const ID3D11Resource*>(pool[n]) != resource)
				continue;
			if (match) {
				writers.Revoke();
				return 0;
			}
			match = n;
		}
		return match;
	}

	inline std::uintptr_t Key(const ID3D11Resource* resource) noexcept
	{
		return reinterpret_cast<std::uintptr_t>(resource);
	}

	// Controller calls once on the render thread before closing the camera
	// bootstrap writer count. Both publications must succeed before GPU mode.
	inline bool SealWriterPool() noexcept
	{
		if (!Enabled() || writers.Revoked())
			return false;
		if (writerPoolSealed.load(std::memory_order_acquire))
			return true;
		const auto* pool = reinterpret_cast<ID3D11Buffer* const*>(image + kVSGeometryPool);
		std::array<const ID3D11Resource*, kVSGeometryBuckets + 1> candidate{};
		bool populated{};
		for (unsigned n = 1; n <= kVSGeometryBuckets; ++n) {
			const auto* resource = static_cast<const ID3D11Resource*>(pool[n]);
			if (!resource)
				continue;
			if (PoolBucket(resource) != n || !writers.Find(Key(resource), true))
				return false;
			candidate[n] = resource;
			populated = true;
		}
		if (!populated)
			return false;
		writerPool = candidate;
		writerPoolSealed.store(true, std::memory_order_release);
		return true;
	}

	inline bool WriterPoolMatches(const Pending& pending) noexcept
	{
		if (!writerPoolSealed.load(std::memory_order_acquire))
			return true;
		const auto slot = pending.worldBytes / 16;
		return slot > 0 && slot < writerPool.size() && writerPool[slot] == pending.worldBuffer;
	}

	inline const std::uintptr_t* MethodTable(ID3D11DeviceContext* ctx) noexcept
	{
		return ctx ? *reinterpret_cast<const std::uintptr_t* const*>(ctx) : nullptr;
	}

	inline void ObserveInstall(ID3D11DeviceContext* ctx) noexcept
	{
		const auto* slots = MethodTable(ctx);
		if (!slots || !slots[14] || !slots[15] || writerContext.load(std::memory_order_acquire)) {
			writers.Revoke();
			return;
		}
		mapHook.store(slots[14], std::memory_order_relaxed);
		unmapHook.store(slots[15], std::memory_order_relaxed);
		ID3D11DeviceContext* empty{};
		if (!writerContext.compare_exchange_strong(empty, ctx, std::memory_order_acq_rel))
			writers.Revoke();
	}

	inline bool HooksMatch(ID3D11DeviceContext* ctx) noexcept
	{
		if (!ctx || writerContext.load(std::memory_order_acquire) != ctx)
			return false;
		const auto* slots = MethodTable(ctx);
		return slots && slots[14] == mapHook.load(std::memory_order_relaxed) &&
			slots[15] == unmapHook.load(std::memory_order_relaxed);
	}

	struct WriteBracket
	{
		ResourceEpoch* epoch{};
		std::uint64_t before{}, after{};
	};

	enum class WriteOrigin { Map, Command };
	class WriteNotice
	{
	public:
		explicit WriteNotice(ID3D11Resource* resource, WriteOrigin origin = WriteOrigin::Map) noexcept
		{
			if (!resource || (origin == WriteOrigin::Command ?
			                      !writerPoolSealed.load(std::memory_order_acquire) : !Enabled()))
				return;
			const auto key = Key(resource);
			epoch_ = writers.Find(key);
			if (!epoch_ && origin == WriteOrigin::Map && PoolBucket(resource))
				epoch_ = writers.Find(key, true);
			if (epoch_)
				ticket_ = epoch_->Begin();
		}

		WriteNotice(const WriteNotice&) = delete;
		WriteNotice& operator=(const WriteNotice&) = delete;
		~WriteNotice() { (void)Complete(); }

		[[nodiscard]] WriteBracket Complete() noexcept
		{
			const auto ticket = std::exchange(ticket_, {});
			if (!epoch_ || !ticket.during)
				return {};
			return { epoch_, ticket.before, epoch_->End(ticket) };
		}

	private:
		ResourceEpoch* epoch_{};
		ResourceEpoch::Ticket ticket_{};
	};

	inline bool WriteCurrent(const Pending& p, std::uint64_t writeEpoch) noexcept
	{
		return p.worldWriter.Current(Key(p.worldBuffer), writeEpoch);
	}

	inline bool RawTechniqueMatches(const Pending& p) noexcept
	{
		const auto* state = globals::state;
		return thread.shader && state && state->currentShader == thread.shader &&
		       Reach::OrdinaryDepthRaw(p.rawTechnique) &&
		       reinterpret_cast<const RE::BSUtilityShader*>(thread.shader)->currentTechnique == p.rawTechnique;
	}

	inline bool Current(const Pending& p) noexcept
	{
		return Enabled() && p.receipt && p.receipt == thread.takenReceipt &&
			p.receipt == thread.pending.receipt && p.worldBuffer == thread.pending.worldBuffer &&
			p.rawTechnique == thread.pending.rawTechnique && RawTechniqueMatches(p) &&
			p.writeEpoch == thread.pending.writeEpoch && p.worldBytes == thread.pending.worldBytes &&
			p.context == thread.context && p.depthEpoch && p.depthEpoch == thread.depthEpoch &&
			thread.depthNesting == 1 && !thread.setupNesting &&
			HooksMatch(p.context) && ContextMatches(p.context) &&
			16 * PoolBucket(p.worldBuffer) == p.worldBytes && WriterPoolMatches(p) && WriteCurrent(p, p.writeEpoch);
	}

	inline bool ShaderMatches() noexcept
	{
		const auto& p = thread.pending;
		const auto* state = globals::state;
		if (!state || !RawTechniqueMatches(p) || !p.nativeVS ||
			state->modifiedVertexDescriptor != 0x2000 || !state->customVertexShader ||
			state->customVertexShader->id != 0x2000 ||
			*globals::game::currentPixelShader || Reflected())
			return false;
		return *globals::game::currentVertexShader == p.nativeVS &&
			p.nativeVS->constantTable[0] == 4 &&
			REX::W32::AsReal(p.nativeVS->constantBuffers[2].buffer) == p.worldBuffer &&
			REX::W32::AsReal(state->customVertexShader->shader) == p.gpuVS;
	}

	struct Depth
	{
		bool entered{};
		Depth(const void* caller, ID3D11DepthStencilView* dsv) noexcept
		{
			if (!Enabled())
				return;
			// Preserve an entered scope's nested invalidation even if it is
			// cancelled after entry. Explicit finite reach sampling is independent.
			if (!thread.depthNesting && !reach.nesting &&
			    !(FramePipeline::Requested() ? FramePipeline::CaptureDepth() : UtilityTrial::CaptureDepth()))
				return;
			entered = true;
			Expire();
			thread.setupFilter = nullptr;
			if (++thread.depthNesting != 1) {
				thread.depthEpoch = 0;
				return;
			}
			thread.context = nullptr;
			thread.dsv = nullptr;
			thread.depthEpoch = 0;
			if (!dsv || !PC(caller, kDepth) || Reflected() || !ContextMatches(globals::d3d::context)) {
				Note(Reach::Event::DepthRejected);
				return;
			}
			Note(Reach::Event::DepthAccepted);
			thread.context = globals::d3d::context;
			thread.dsv = dsv;
			thread.depthEpoch = epoch.fetch_add(1, std::memory_order_relaxed) + 1;
		}
		~Depth()
		{
			if (entered) {
				Expire();
				--thread.depthNesting;
				thread.setupFilter = nullptr;
				thread.depthEpoch = 0;
				thread.context = nullptr;
				thread.dsv = nullptr;
			}
		}
	};

	struct Setup
	{
		bool entered{};
		Setup(RE::BSShader* shader, RE::BSRenderPass* pass, const void* caller) noexcept
		{
			if (!thread.depthEpoch || !Enabled())
				return;
			entered = true;
			Expire();
			Note(Reach::Event::SetupSeen);
			if (++thread.setupNesting != 1 || !PC(caller, kSetup)) {
				Note(Reach::Event::SetupCaller);
				return;
			}
			if (!pass || !pass->geometry || pass->shader != shader || !shader ||
				shader->shaderType.get() != RE::BSShader::Type::Utility || !ContextMatches(thread.context)) {
				Note(Reach::Event::SetupPass);
				return;
			}
			const auto rawTechnique = reinterpret_cast<const RE::BSUtilityShader*>(shader)->currentTechnique;
			if (reach.nesting && globals::state) {
				reach.Descriptors(rawTechnique, globals::state->modifiedVertexDescriptor);
				if (*globals::game::currentPixelShader)
					Note(Reach::Event::NativePS);
			}
			auto* geometry = pass->geometry;
			if (*reinterpret_cast<const std::uintptr_t*>(geometry) != image + kTriShapeVtable ||
				geometry->GetType().get() != RE::BSGeometry::Type::kTriShape || (geometry->GetFlags02() & 8)) {
				Note(Reach::Event::Shape);
				return;
			}
			const auto& data = geometry->GetGeometryRuntimeData();
			if (!data.rendererData || data.skinInstance || (data.alphaProperty &&
				(data.alphaProperty->GetAlphaTesting() || data.alphaProperty->GetAlphaBlending()))) {
				Note(Reach::Event::Alpha);
				return;
			}
			const auto* state = globals::state;
			auto* nativeVS = *globals::game::currentVertexShader;
			auto* custom = state ? state->customVertexShader : nullptr;
			if (!nativeVS || !custom || !custom->shader) {
				Note(Reach::Event::UnavailableShader);
				return;
			}
			auto* vertex = REX::W32::AsReal(data.rendererData->vertexBuffer);
			auto* index = REX::W32::AsReal(data.rendererData->indexBuffer);
			const auto count = 3u * static_cast<RE::BSTriShape*>(geometry)->GetTrishapeRuntimeData().triangleCount;
			if (thread.setupFilter && vertex && index && count && Reach::OrdinaryDepthRaw(rawTechnique) &&
			    state->currentShader == shader && state->modifiedVertexDescriptor == 0x2000 &&
			    custom->id == 0x2000 && !*globals::game::currentPixelShader && !Reflected() && nativeVS->constantTable[0] == 4 &&
			    !thread.setupFilter->MightContain(reinterpret_cast<std::uintptr_t>(vertex),
				    reinterpret_cast<std::uintptr_t>(index))) {
				// The original setup still runs. This records no World or binding proof.
				thread.setupNegative = count;
				++thread.skippedSetups;
				return;
			}
			auto& p = thread.pending;
			p = {};
			p.pass = pass;
			p.geometry = geometry;
			p.rendererData = data.rendererData;
			p.nativeVS = nativeVS;
			p.gpuVS = REX::W32::AsReal(custom->shader);
			p.worldBuffer = REX::W32::AsReal(nativeVS->constantBuffers[2].buffer);
			p.vertexBuffer = vertex;
			p.indexBuffer = index;
			p.expectedMainDSV = thread.dsv;
			p.context = thread.context;
			p.depthEpoch = thread.depthEpoch;
			p.rawTechnique = rawTechnique;
			p.indexCount = count;
			p.worldBytes = 16 * PoolBucket(p.worldBuffer);
			thread.shader = shader;
			thread.affineStack = nullptr;
			if (nativeVS->constantTable[0] != 4)
				Note(Reach::Event::Table);
			if (p.worldBytes < 80)
				Note(Reach::Event::WorldPool);
			if (!p.indexCount || p.worldBytes < 80 || !p.vertexBuffer || !p.indexBuffer) {
				if (!p.indexCount || !p.vertexBuffer || !p.indexBuffer)
					Note(Reach::Event::GeometryBuffers);
			} else if (!ShaderMatches()) {
				Note(Reach::Event::ShaderWitness);
			} else if (!HooksMatch(p.context)) {
				Note(Reach::Event::WriterHooks);
			} else if (!(p.worldWriter = writers.FindBorrow(Key(p.worldBuffer), true))) {
				if (reach.nesting)
					Note(writers.Revoked() ? Reach::Event::WriterRevoked : Reach::Event::WriterEnroll);
			} else {
				Note(Reach::Event::SetupArmed);
				thread.sequence.Begin();
			}
		}
		~Setup()
		{
			if (!entered)
				return;
			--thread.setupNesting;
			if (!thread.setupNesting && thread.setupFilter && thread.setupNegative && thread.depthEpoch &&
			    thread.sequence.step == Step::Idle) {
				const auto count = thread.setupNegative;
				Expire();
				thread.setupNative = count;
				return;
			}
			if (thread.setupNesting != 0 || thread.sequence.step != Step::Unmapped ||
				!thread.depthEpoch || !ShaderMatches() ||
				!ContextMatches(thread.context) || !HooksMatch(thread.context) ||
				!WriteCurrent(thread.pending, thread.pending.writeEpoch) ||
				thread.nextReceipt == (std::numeric_limits<std::uint64_t>::max)()) {
				if (thread.sequence.step == Step::Unmapped)
					Note(Reach::Event::SetupClose);
				Expire();
			} else if (thread.sequence.Advance(Step::Unmapped, Step::Pending)) {
				thread.pending.receipt = ++thread.nextReceipt;
				Note(Reach::Event::Pending);
			}
		}
	};

	inline void Restore() noexcept
	{
		if (thread.depthNesting)
			Expire();
	}

	inline void MapResult(const void* caller, const void* returnSlot, ID3D11DeviceContext* ctx,
		ID3D11Resource* resource, UINT subresource, D3D11_MAP map, UINT flags, HRESULT result,
		const D3D11_MAPPED_SUBRESOURCE* descriptor, WriteBracket write) noexcept
	{
		if (!Enabled() || thread.sequence.step == Step::Idle)
			return;
		const auto& p = thread.pending;
		const bool target = resource == static_cast<ID3D11Resource*>(p.worldBuffer);
		if (!target && !PC(caller, kMap) && !PC(caller, kPSMap))
			return;
		const auto stack = reinterpret_cast<std::uintptr_t>(returnSlot);
		if (!target || !RawTechniqueMatches(p) || ctx != p.context || !PC(caller, kMap) || subresource ||
			map != D3D11_MAP_WRITE_DISCARD || flags || result != S_OK || !descriptor || !stack ||
			reinterpret_cast<std::uintptr_t>(descriptor) != stack + 0x40 ||
			!write.after || !p.worldWriter.Contains(write.epoch) ||
			!WriteCurrent(p, write.after)) {
			Note(Reach::Event::MapProof);
			Expire();
			return;
		}
		const auto address = reinterpret_cast<std::uintptr_t>(descriptor->pData);
		if (!ValidMapAddress(address) || !thread.sequence.Advance(Step::Setup, Step::Mapped)) {
			Note(Reach::Event::MapProof);
			Expire();
			return;
		}
		thread.mapped = address;
		thread.mapReturnSlot = returnSlot;
		thread.mapEpoch = write.after;
		Note(Reach::Event::Mapped);
	}

	inline void UnmapResult(const void* caller, const void* returnSlot, ID3D11DeviceContext* ctx,
		ID3D11Resource* resource, UINT subresource, WriteBracket write) noexcept
	{
		if (!Enabled() || thread.sequence.step == Step::Idle)
			return;
		auto& p = thread.pending;
		if (resource != static_cast<ID3D11Resource*>(p.worldBuffer) && !PC(caller, kUnmap))
			return;
		if (resource != static_cast<ID3D11Resource*>(p.worldBuffer) || !RawTechniqueMatches(p) || ctx != p.context ||
			subresource || !PC(caller, kUnmap) || returnSlot != thread.mapReturnSlot ||
			!write.after || write.before != thread.mapEpoch || !p.worldWriter.Contains(write.epoch) ||
			!WriteCurrent(p, write.after) || !thread.sequence.Advance(Step::Copied, Step::Unmapped)) {
			Note(Reach::Event::UnmapProof);
			Expire();
			return;
		}
		p.writeEpoch = write.after;
		ClearMap();
		Note(Reach::Event::Unmapped);
	}

	inline const void* AffineStackAt(const void* returnSlot) noexcept
	{
		// Native caller's RSP before CALL is eight bytes above the return slot.
		return reinterpret_cast<const void*>(reinterpret_cast<std::uintptr_t>(returnSlot) + 0x98);
	}

	inline void AffineThunk(void* output, const RE::NiTransform* transform)
	{
		const REL::Relocation<void (*)(void*, const RE::NiTransform*)> original{ image + 0x12C3440 };
		original(output, transform);
		if (!Enabled() || thread.sequence.step == Step::Idle)
			return;
		const auto* geo = thread.pending.geometry;
		if (!PC(_ReturnAddress(), kAffine) || !RawTechniqueMatches(thread.pending) ||
			_AddressOfReturnAddress() != thread.mapReturnSlot ||
			output != AffineStackAt(_AddressOfReturnAddress()) || !WriteCurrent(thread.pending, thread.mapEpoch) ||
			!geo || reinterpret_cast<std::uintptr_t>(transform) != reinterpret_cast<std::uintptr_t>(geo) + 0x7C) {
			Note(Reach::Event::AffineProof);
			Expire();
			return;
		}
		if (thread.sequence.Advance(Step::Mapped, Step::Affine)) {
			// The camera-relative subtraction is the one part that needs refreshing
			// when the eye moves. Later consumers still check all 16 uploaded words.
			if (FramePipeline::Requested()) {
				static_assert(sizeof(RE::NiTransform) == 52);
				std::memcpy(thread.pending.absolute.data(), &transform->translate, 12);
				std::memcpy(thread.pending.origin.data(), reinterpret_cast<const void*>(image + 0x302820C), 12);
			}
			Note(Reach::Event::Affine);
			thread.affineStack = output;
		}
	}

	#include "UtilityTransposeProvider.inl"

	inline void* TransposeThunk(void* output, const void* source)
	{
		const REL::Relocation<void* (*)(void*, const void*)> original{ image + 0x134C1DC };
		if (!Enabled() || thread.sequence.step == Step::Idle)
			return original(output, source);
		if (!PC(_ReturnAddress(), kTranspose) || !RawTechniqueMatches(thread.pending) ||
			_AddressOfReturnAddress() != thread.mapReturnSlot ||
			!source || source == output || source != AffineStackAt(_AddressOfReturnAddress()) ||
			source != thread.affineStack || !IsWorldDestination(thread.mapped, reinterpret_cast<std::uintptr_t>(output)) ||
			!DisjointStackSource(reinterpret_cast<std::uintptr_t>(source), thread.mapped, thread.pending.worldBytes) ||
			!WriteCurrent(thread.pending, thread.mapEpoch) || thread.sequence.step != Step::Affine ||
			!TransposeProviderIntact()) {
			Note(Reach::Event::TransposeProof);
			Expire();
			return original(output, source);
		}
		const auto mapping = thread.mapEpoch;
		std::array<std::uint32_t, 16> local{};
		std::memcpy(local.data(), source, sizeof(local));
		void* result = reinterpret_cast<void* (*)(void*, const void*)>(verifiedTranspose)(output, source);
		// The native SIMD transpose stores all four rows but leaves RAX unspecified.
		if (!mapping || mapping != thread.mapEpoch || !WriteCurrent(thread.pending, mapping) ||
			!TransposeProviderIntact() || !thread.sequence.Advance(Step::Affine, Step::Copied)) {
			Note(Reach::Event::TransposeProof);
			Expire();
			return result;
		}
		thread.pending.words = Transpose(local);
		thread.affineStack = nullptr;
		Note(Reach::Event::Copied);
		return result;
	}

	inline UINT TakeSetupNegative(ID3D11DeviceContext* ctx, const void* caller, UINT count, UINT first, INT base) noexcept
	{
		if (!thread.setupFilter || !thread.setupNative)
			return 0;
		const auto expected = std::exchange(thread.setupNative, 0u);
		return thread.depthNesting == 1 && !thread.setupNesting && thread.depthEpoch &&
		       ctx == thread.context && PC(caller, kDraw) && !first && !base && count == expected ? count : 0;
	}

	inline std::optional<Pending> Take(ID3D11DeviceContext* ctx, const void* caller,
		UINT count, UINT first, INT base) noexcept
	{
		if (!Enabled())
			return std::nullopt;
		Note(Reach::Event::TakeAttempt);
		if (reach.nesting && PC(caller, kDraw))
			Note(Reach::Event::OrdinaryIndexed);
		if (!thread.sequence.Take()) {
			Expire();
			return std::nullopt;
		}
		const auto reject = []() -> std::optional<Pending> {
			Expire();
			Note(Reach::Event::TakeRejected);
			return std::nullopt;
		};
		const auto& p = thread.pending;
		if (!thread.depthEpoch || p.depthEpoch != thread.depthEpoch || thread.setupNesting ||
			ctx != p.context || !ContextMatches(ctx) || !PC(caller, kDraw) ||
			first || base || count != p.indexCount || !ShaderMatches())
			return reject();
		if (!p.pass || p.pass->geometry != p.geometry || p.pass->shader != thread.shader)
			return reject();
		const auto& data = p.geometry->GetGeometryRuntimeData();
		if (data.rendererData != p.rendererData || !data.rendererData || data.skinInstance ||
			REX::W32::AsReal(data.rendererData->vertexBuffer) != p.vertexBuffer ||
			REX::W32::AsReal(data.rendererData->indexBuffer) != p.indexBuffer)
			return reject();
		thread.takenReceipt = p.receipt;
		if (!Current(p)) {
			Note(Reach::Event::TakeLease);
			return reject();
		}
		Note(Reach::Event::TakeAccepted);
		return p;
	}

	template <std::size_t N>
	inline bool At(std::uintptr_t rva, const std::array<unsigned char, N>& bytes) noexcept
	{
		return std::memcmp(reinterpret_cast<const void*>(image + rva), bytes.data(), N) == 0;
	}

	inline bool Install()
	{
		if (Enabled() || !RequestedAtStartup())
			return Enabled();
		image = REL::Module::get().base();
		if (!At(kAffineCall, std::array<unsigned char, 5>{ 0xE8, 0x3D, 0x45, 0xFB, 0xFF }) ||
			!At(kTransposeCall, std::array<unsigned char, 5>{ 0xE8, 0xB8, 0xD2, 0x03, 0x00 }) ||
			!At(kMap - 3, std::array<unsigned char, 3>{ 0xFF, 0x50, 0x70 }) ||
			!At(kUnmap - 3, std::array<unsigned char, 3>{ 0xFF, 0x50, 0x78 }) ||
			!At(kDraw - 3, std::array<unsigned char, 3>{ 0xFF, 0x50, 0x60 })) {
			logger::warn("[UtilityWorldCapture] unexpected native call instructions");
			return false;
		}
		if (!CaptureTransposeProvider()) {
			logger::warn("[UtilityWorldCapture] could not certify the local native transpose provider");
			return false;
		}
		const auto* vt = reinterpret_cast<const std::uintptr_t*>(image + 0x18685B0);
		if (vt[6] != image + 0x130EC70 || vt[7] != image + 0x1310300) {
			logger::warn("[UtilityWorldCapture] Utility SetupGeometry/RestoreGeometry already owned");
			return false;
		}
		auto& trampoline = SKSE::GetTrampoline();
		const auto free = trampoline.free_size();
		if (free < Reach::kTrampolineBytes) {
			logger::warn("[UtilityWorldCapture] needs {} trampoline bytes, {} free", Reach::kTrampolineBytes, free);
			return false;
		}
		trampoline.write_call<5>(image + kAffineCall, AffineThunk);
		trampoline.write_call<5>(image + kTransposeCall, TransposeThunk);
		installed.store(true, std::memory_order_release);
		logger::info("[UtilityWorldCapture] observing ordinary Utility World from stack storage");
		return true;
	}
}
