#include "StaticSources.h"

#include "SourceStore.h"
#include "FinalDropRoute.h"
#include "PositionCopy.h"
#include "LayoutWitness.h"
#include "UtilityQueryObserver.h"
#include "WriterShadow.h"

#include <array>
#include <atomic>
#include <bit>
#include <filesystem>
#include <intrin.h>
#include <limits>
#include <mutex>

namespace FramePipeline::Sources
{
	namespace
	{
		using Microsoft::WRL::ComPtr;
		using Make = void* (*)(void*, RE::NiStream*, std::uint64_t, std::uint32_t, std::uint32_t);
		using Drop = void (*)(void*, void*);
		constexpr std::uintptr_t Factory = 0x1E10A50;
		constexpr std::uintptr_t MakeSlot = 0x186BF90;
		constexpr std::uintptr_t DropSlot = 0x186BFA8;
		constexpr std::uintptr_t MakeEntry = 0x1327EE0;
		constexpr std::uintptr_t DropEntry = 0x1327FB0;
		constexpr std::uintptr_t LoadReturn = 0xC67070;
		constexpr std::uintptr_t NativeMake = 0xD6B8D0;
		constexpr std::uintptr_t NativeDrop = 0xD6C320;
		constexpr std::uint64_t MakeHash = 0x89E453AE52CF1447;
		constexpr std::uint64_t DropHash = 0x1524A336CFFF436A;
		constexpr std::size_t MakeBytes = 567;
		constexpr std::size_t DropBytes = 108;

		struct NativeHeader
		{
			ID3D11Buffer* vb{};
			ID3D11Buffer* ib{};
			std::uint64_t descriptor{};
			std::uint32_t refCount{}, padding{};
			const void* rawVB{};
			const void* rawIB{};
		};
		static_assert(sizeof(NativeHeader) == 0x30 && offsetof(NativeHeader, rawVB) == 0x20 &&
			offsetof(NativeHeader, rawIB) == 0x28);

		struct Pins
		{
			ComPtr<ID3D11Buffer> vb, ib;
		};

		std::uintptr_t image{};
		Make make{};
		Drop drop{};
		Detail::FinalDropRoute finalDrop;
		std::array<std::uint8_t, MakeBytes> verifiedMake;
		std::atomic<DropHistory*> history{};

		bool DescribeDrop(std::uintptr_t key, Mesh mesh, DropDescription& d) noexcept;
		std::mutex activation;
		std::atomic<Store*> live{};
		std::atomic<Store*> reportingStore{};
		std::atomic_bool installed{};
		bool revoked{};
		constexpr char awaitingWriters[] = "waiting-writers";
		std::atomic<const char*> status{ "off" };
		std::atomic_uint64_t eligibleCreates{}, rejectedCreates{};
		std::atomic_bool wideStride{};

		enum class Outcome {
			OtherCaller, BeforeEpoch, PositionFlag, Stride, MeshCounts, MeshBytes,
			FactoryCode, CreationDevice, NativeNull, HeaderRead, HeaderState, MirrorRange,
			VbIdentity, VbDevice, VbDescription, IbIdentity, IbDevice, IbDescription,
			Reservation, MirrorRead, AuthorityAfterCopy, IndexPayload, RetiredBeforePublish, Allocation, Accepted
		};
		static_assert(static_cast<std::size_t>(Outcome::Accepted) + 1 == EnrollmentNames.size());
		std::array<std::atomic_uint64_t, EnrollmentNames.size()> outcomes{};

		void Note(Outcome result) noexcept
		{
			outcomes[static_cast<std::size_t>(result)].fetch_add(1, std::memory_order_relaxed);
		}

		Outcome MeshGate(Mesh mesh) noexcept
		{
			if (!(mesh.descriptor & (std::uint64_t{ 1 } << 44)))
				return Outcome::PositionFlag;
			const auto stride = mesh.Stride();
			if (stride < 16 || (!wideStride.load(std::memory_order_relaxed) && stride != 28 && stride != 32 && stride != 40))
				return Outcome::Stride;
			if (mesh.vertexCount < 3 || mesh.vertexCount > 65535 ||
			    mesh.indexCount < 3 || mesh.indexCount > 3u * 65535 || mesh.indexCount % 3)
				return Outcome::MeshCounts;
			return mesh.Bytes() <= MaxMeshBytes ? Outcome::Accepted : Outcome::MeshBytes;
		}

		std::atomic_uint64_t positionScratchMiss{};

		bool CompactPositionsRequested() noexcept
		{
			static const bool requested = [] {
				std::error_code error;
				return std::filesystem::is_regular_file(
					"Data/SKSE/Plugins/CommunityShaders/FramePipelineCompactSources.enable", error);
			}();
			return requested;
		}

		// Isolate source coverage from atlas capacity. Count, per-mesh and
		// scratch caps stay in force under both memory budgets.
		std::size_t PayloadLimit() noexcept
		{
			static const auto bytes = []() -> std::size_t {
				if (!CompactPositionsRequested())
					return MaxSourceBytes;
				std::error_code error;
				const bool expanded = std::filesystem::is_regular_file(
					"Data/SKSE/Plugins/CommunityShaders/FramePipelineExpandedSources.enable", error);
				return (expanded ? 224u * 1024u * 1024u : MaxSourceBytes) - PositionScratch::Bytes;
			}();
			return bytes;
		}

		Store& Registry()
		{
			const auto compact = CompactPositionsRequested();
			static const bool filterMisses = [] {
				std::error_code error;
				return std::filesystem::is_regular_file(
				    "Data/SKSE/Plugins/CommunityShaders/FramePipelineSourceMissFilter.enable", error);
			}();
			static Store registry(PayloadLimit(), MaxSources,
			    compact, filterMisses);
			return registry;
		}

		bool ReadOwned(const void* input, void* output, std::size_t bytes) noexcept
		{
			SIZE_T copied{};
			return input && ::ReadProcessMemory(::GetCurrentProcess(), input, output, bytes, &copied) && copied == bytes;
		}

		bool CopyVertexPayload(const void* raw, StaticSource& draft) noexcept
		{
			if (!draft.compactPositions)
				return ReadOwned(raw, draft.vertices.data(), draft.vertices.size());
			static PositionScratch scratch;
			const auto result = scratch.With([&](std::span<std::byte> staging) noexcept {
				return CopyPositions(draft.mesh, raw, draft.vertices, staging, ReadOwned);
			});
			if (result == PositionScratch::Result::Busy)
				positionScratchMiss.fetch_add(1, std::memory_order_relaxed);
			return result == PositionScratch::Result::Copied;
		}

		std::uint64_t HashBytes(const std::uint8_t* bytes, std::size_t size) noexcept
		{
			std::uint64_t hash = 0xCBF29CE484222325;
			for (std::size_t at = 0; at != size; ++at)
				hash = (hash ^ bytes[at]) * 0x100000001B3;
			return hash;
		}

		std::uint64_t HashCode(std::uintptr_t offset, std::size_t size) noexcept
		{
			return HashBytes(reinterpret_cast<const std::uint8_t*>(image + offset), size);
		}

		bool FinalDropRequested() noexcept
		{
			static const bool requested = [] {
				std::error_code error;
				return std::filesystem::is_regular_file(
					"Data/SKSE/Plugins/CommunityShaders/FramePipelineSourceFinalDrop.enable", error);
			}();
			return requested;
		}

		bool CodeIntact() noexcept
		{
			return REL::verify_code(image + LoadReturn - 4,
				std::array<std::uint8_t, 11>{ 0x41, 0xFF, 0x52, 0x10, 0x48, 0x89, 0x87, 0x38, 0x01, 0, 0 }) &&
				REL::verify_code(image + MakeEntry,
				std::array<std::uint8_t, 12>{ 0x48, 0x8D, 0x0D, 0xA9, 0x05, 0xD0, 0x01, 0xE9, 0xE4, 0x39, 0xA4, 0xFF }) &&
				REL::verify_code(image + DropEntry,
				std::array<std::uint8_t, 12>{ 0x48, 0x8D, 0x0D, 0xD9, 0x04, 0xD0, 0x01, 0xE9, 0x64, 0x43, 0xA4, 0xFF }) &&
				(finalDrop.Active() ? REL::verify_code(image + NativeMake, verifiedMake) && finalDrop.Intact() :
				 HashCode(NativeMake, MakeBytes) == MakeHash && HashCode(NativeDrop, DropBytes) == DropHash);
		}

		bool DescribeDrop(std::uintptr_t key, Mesh mesh, DropDescription& d) noexcept
		{
			NativeHeader h{};
			if (!ReadOwned(reinterpret_cast<void*>(key), &h, sizeof(h)) || mesh.descriptor != h.descriptor)
				return false;
			d = { key, reinterpret_cast<std::uintptr_t>(h.vb), reinterpret_cast<std::uintptr_t>(h.ib),
				reinterpret_cast<std::uintptr_t>(h.rawVB), reinterpret_cast<std::uintptr_t>(h.rawIB), mesh, h.refCount };
			return true;
		}

		bool Disjoint(const void* left, std::size_t leftSize, const void* right, std::size_t rightSize) noexcept
		{
			const auto l = reinterpret_cast<std::uintptr_t>(left);
			const auto r = reinterpret_cast<std::uintptr_t>(right);
			constexpr auto limit = (std::numeric_limits<std::uintptr_t>::max)();
			return l && r && leftSize && rightSize && leftSize <= limit - l && rightSize <= limit - r &&
				(l + leftSize <= r || r + rightSize <= l);
		}

		// The D3D11 writer shadow observes ID3D11Resource*. Require an exact
		// typed alias and a COM identity round-trip for every enrolled buffer.
		bool BufferIdentity(ID3D11Buffer* buffer, ID3D11Resource* resource, IUnknown* identity) noexcept
		{
			ComPtr<ID3D11Buffer> typed;
			ComPtr<ID3D11Resource> returned;
			ComPtr<IUnknown> canonical;
			return buffer && resource && identity && resource == static_cast<ID3D11Resource*>(buffer) &&
			       SUCCEEDED(identity->QueryInterface(IID_PPV_ARGS(typed.GetAddressOf()))) && typed.Get() == buffer &&
			       SUCCEEDED(identity->QueryInterface(IID_PPV_ARGS(returned.GetAddressOf()))) && returned.Get() == resource &&
			       SUCCEEDED(resource->QueryInterface(IID_PPV_ARGS(canonical.GetAddressOf()))) && canonical.Get() == identity;
		}

		Outcome ExactBuffer(ID3D11Buffer* buffer, ID3D11Device* expected, std::size_t width, UINT bind) noexcept
		{
			ComPtr<ID3D11Resource> resource;
			ComPtr<IUnknown> identity;
			ComPtr<ID3D11Device> owner;
			if (FAILED(buffer->QueryInterface(IID_PPV_ARGS(resource.GetAddressOf()))) ||
				FAILED(buffer->QueryInterface(IID_PPV_ARGS(identity.GetAddressOf()))) ||
				!BufferIdentity(buffer, resource.Get(), identity.Get()))
				return bind == D3D11_BIND_VERTEX_BUFFER ? Outcome::VbIdentity : Outcome::IbIdentity;
			buffer->GetDevice(owner.GetAddressOf());
			if (owner.Get() != expected)
				return bind == D3D11_BIND_VERTEX_BUFFER ? Outcome::VbDevice : Outcome::IbDevice;
			D3D11_BUFFER_DESC desc{};
			buffer->GetDesc(&desc);
			if (desc.ByteWidth != width || desc.Usage != D3D11_USAGE_DEFAULT || desc.BindFlags != bind ||
			    desc.CPUAccessFlags || desc.MiscFlags || desc.StructureByteStride)
				return bind == D3D11_BIND_VERTEX_BUFFER ? Outcome::VbDescription : Outcome::IbDescription;
			return Outcome::Accepted;
		}

		void* MakeThunk(void*, RE::NiStream*, std::uint64_t, std::uint32_t, std::uint32_t);
		void DropThunk(void*, void*);

		bool FactorySlotsIntact() noexcept
		{
			return installed.load(std::memory_order_acquire) &&
				*reinterpret_cast<const std::uintptr_t*>(image + MakeSlot) == reinterpret_cast<std::uintptr_t>(&MakeThunk) &&
				*reinterpret_cast<const std::uintptr_t*>(image + DropSlot) == reinterpret_cast<std::uintptr_t>(&DropThunk);
		}

		bool SlotsIntact() noexcept
		{
			return FactorySlotsIntact() && (!finalDrop.Active() || finalDrop.Intact());
		}

		Outcome Retain(Store& store, std::uint64_t epoch, void* shape, Mesh mesh, ID3D11Device* device)
		{
			NativeHeader header;
			if (!ReadOwned(shape, &header, sizeof(header)))
				return Outcome::HeaderRead;
			if (header.descriptor != mesh.descriptor || header.refCount != 1 || !header.vb || !header.ib || header.vb == header.ib)
				return Outcome::HeaderState;
			if (!Disjoint(header.rawVB, mesh.VertexBytes(), header.rawIB, mesh.IndexBytes()) ||
			    !Disjoint(shape, sizeof(header), header.rawVB, mesh.VertexBytes()) ||
			    !Disjoint(shape, sizeof(header), header.rawIB, mesh.IndexBytes()))
				return Outcome::MirrorRange;
			const auto vertex = ExactBuffer(header.vb, device, mesh.VertexBytes(), D3D11_BIND_VERTEX_BUFFER);
			if (vertex != Outcome::Accepted)
				return vertex;
			const auto index = ExactBuffer(header.ib, device, mesh.IndexBytes(), D3D11_BIND_INDEX_BUFFER);
			if (index != Outcome::Accepted)
				return index;

			auto pins = std::make_shared<Pins>();
			pins->vb = header.vb;
			pins->ib = header.ib;
			auto draft = store.Begin(epoch, { shape, header.vb, header.ib }, mesh, pins);
			if (!draft)
				return Outcome::Reservation;
			const auto id = draft->id;
			const auto cancel = SKSE::stl::scope_exit([&]() noexcept { store.Cancel(shape, id); });
			draft->vertices.resize(draft->PayloadVertexBytes());
			draft->indices.resize(mesh.IndexBytes());
			if (!CopyVertexPayload(header.rawVB, *draft) ||
			    !ReadOwned(header.rawIB, draft->indices.data(), draft->indices.size()))
				return Outcome::MirrorRead;
			if (!SlotsIntact() || Detail::CreationDevice() != device)
				return Outcome::AuthorityAfterCopy;
			Store::PublishFailure failure{};
			if (store.Publish(shape, std::move(draft), &failure))
				return Outcome::Accepted;
			return failure == Store::PublishFailure::Retired ? Outcome::RetiredBeforePublish : Outcome::IndexPayload;
		}

		void* MakeThunk(void* provider, RE::NiStream* stream, std::uint64_t descriptor,
			std::uint32_t vertices, std::uint32_t indices)
		{
			const auto caller = reinterpret_cast<std::uintptr_t>(_ReturnAddress());
			if (caller != image + LoadReturn || reinterpret_cast<std::uintptr_t>(provider) != image + Factory) {
				Note(Outcome::OtherCaller);
				return make(provider, stream, descriptor, vertices, indices);
			}
			auto* store = live.load(std::memory_order_acquire);
			const auto epoch = store ? store->Epoch() : 0;
			if (!epoch) {
				Note(Outcome::BeforeEpoch);
				return make(provider, stream, descriptor, vertices, indices);
			}

			const Mesh mesh{ descriptor, vertices, indices };
			auto outcome = MeshGate(mesh);
			ID3D11Device* creator{};
			if (outcome == Outcome::Accepted) {
				if (!FactorySlotsIntact() || !CodeIntact())
					outcome = Outcome::FactoryCode;
				else if (!(creator = Detail::CreationDevice()))
					outcome = Outcome::CreationDevice;
			}
			auto* result = make(provider, stream, descriptor, vertices, indices);
			eligibleCreates.fetch_add(1, std::memory_order_relaxed);
			if (auto* ledger = history.load(std::memory_order_acquire))
				ledger->Created(reinterpret_cast<std::uintptr_t>(result));
			// A new producer return invalidates the previous identity even
			// when this result cannot be retained or uploaded.
			if (result && store->HasEntries())
				store->Drop(result);
			if (outcome == Outcome::Accepted) {
				if (!result)
					outcome = Outcome::NativeNull;
				else if (!CodeIntact() || Detail::CreationDevice() != creator)
					outcome = Outcome::AuthorityAfterCopy;
				else
					try {
						outcome = Retain(*store, epoch, result, mesh, creator);
					} catch (...) {
						outcome = Outcome::Allocation;
					}
			}
			Note(outcome);
			if (outcome != Outcome::Accepted)
				rejectedCreates.fetch_add(1, std::memory_order_relaxed);
			return result;
		}

		void Retire(void* shape, bool exactFinal) noexcept
		{
			if (auto* store = live.load(std::memory_order_acquire); store && store->HasEntries()) {
				if (auto* ledger = history.load(std::memory_order_acquire)) {
					const auto held = store->Acquire(shape);
					DropDescription value{};
					if (held && DescribeDrop(reinterpret_cast<std::uintptr_t>(shape), held->mesh, value) &&
						(!exactFinal || !value.refs)) {
						// The ledger stores the pre-release count. The native
						// last-owner edge itself establishes the exact old count.
						if (exactFinal)
							value.refs = 1;
						ledger->Retired(value);
					}
				}
				store->Drop(shape);
			}
		}

		void FinalFreeThunk(void* shape, std::uint32_t size) noexcept
		{
			Retire(shape, true);
			finalDrop.Forward()(shape, size);
		}

		void DropThunk(void* provider, void* shape)
		{
			if (!finalDrop.Active() || !finalDrop.Intact())
				Retire(shape, false);
			drop(provider, shape);
		}
	}

	bool Requested() noexcept
	{
		static const bool requested = [] {
			std::error_code error;
			return std::filesystem::is_regular_file("Data/SKSE/Plugins/CommunityShaders/FramePipelineUtilitySources.enable", error);
		}();
		return requested;
	}

	std::size_t TrampolineReserve() noexcept
	{
		return LayoutReserve() + (FinalDropRequested() ? Detail::FinalDropRoute::StubBytes : 0);
	}

	bool Install() noexcept
	{
		if (!Requested())
			return false;
		if (REL::Module::get().version() != SKSE::RUNTIME_SSE_1_5_97) {
			status.store("runtime");
			return false;
		}
		const auto& module = REL::Module::get();
		image = module.base();
		const auto& text = module.segment(REL::Segment::textx);
		const auto inside = [&](std::uintptr_t rva, std::size_t bytes) {
			const auto address = image + rva;
			return address >= text.address() && bytes <= text.size() &&
				address - text.address() <= text.size() - bytes;
		};
		const auto stockMake = image + MakeEntry;
		const auto stockDrop = image + DropEntry;
		if (!inside(NativeMake, MakeBytes) || !inside(NativeDrop, DropBytes) ||
			!inside(LoadReturn - 4, 11) || !inside(MakeEntry, 12) || !inside(DropEntry, 12) ||
			!CodeIntact() || !REL::verify_code(image + MakeSlot, &stockMake, sizeof(stockMake)) ||
			!REL::verify_code(image + DropSlot, &stockDrop, sizeof(stockDrop))) {
			status.store("native-signature");
			return false;
		}

		std::error_code error;
		if (std::filesystem::is_regular_file(
		        "Data/SKSE/Plugins/CommunityShaders/FramePipelineDropHistory.observe", error)) {
			static DropHistory ledger;
			history.store(&ledger, std::memory_order_release);
		}
		wideStride.store(std::filesystem::is_regular_file(
			"Data/SKSE/Plugins/CommunityShaders/FramePipelineSourceWideStride.enable", error), std::memory_order_relaxed);
		make = reinterpret_cast<Make>(stockMake);
		drop = reinterpret_cast<Drop>(stockDrop);
		const auto makeThunk = reinterpret_cast<std::uintptr_t>(&MakeThunk);
		const auto dropThunk = reinterpret_cast<std::uintptr_t>(&DropThunk);
		using PointerBytes = std::array<std::uint8_t, sizeof(std::uintptr_t)>;
		if (!REL::safe_write(image + DropSlot, dropThunk, std::bit_cast<PointerBytes>(stockDrop))) {
			status.store("drop-slot");
			return false;
		}
		if (!REL::safe_write(image + MakeSlot, makeThunk, std::bit_cast<PointerBytes>(stockMake))) {
			(void)REL::safe_write(image + DropSlot, stockDrop, std::bit_cast<PointerBytes>(dropThunk));
			status.store("make-slot");
			return false;
		}
		if (FinalDropRequested()) {
			// BeforeDevice runs before factory interception. A live renderer device
			// means the narrow startup installation opportunity has already closed.
			constexpr auto rendererDevice = 0x30284D8;
			std::memcpy(verifiedMake.data(), reinterpret_cast<const void*>(image + NativeMake), verifiedMake.size());
			const auto result = *reinterpret_cast<const std::uintptr_t*>(image + rendererDevice) ||
			                    HashBytes(verifiedMake.data(), verifiedMake.size()) != MakeHash ?
				Detail::FinalDropRoute::Result::Unavailable : finalDrop.Install(image, FinalFreeThunk);
			if (result == Detail::FinalDropRoute::Result::Unsafe) {
				(void)REL::safe_write(image + MakeSlot, stockMake, std::bit_cast<PointerBytes>(makeThunk));
				(void)REL::safe_write(image + DropSlot, stockDrop, std::bit_cast<PointerBytes>(dropThunk));
				status.store("final-drop-unsafe");
				return false;
			}
			logger::info("[StaticSources] final drop {}", result == Detail::FinalDropRoute::Result::Installed ?
				(finalDrop.UsesEngineFixesTbb() ? "active, Engine Fixes 7.0.20 TBB" : "active, native allocator") :
				"unavailable; conservative retirement");
		}
		installed.store(true, std::memory_order_release);
		status.store(awaitingWriters);
		Detail::InstallLayoutWitness();
		return true;
	}

	namespace Detail
	{
		void NoteWriterFailure(const char* reason) noexcept
		{
			const char* waiting = awaitingWriters;
			status.compare_exchange_strong(waiting, reason);
		}

		bool ActivateSources() noexcept try
		{
			std::scoped_lock lock(activation);
			if (revoked)
				return false;
			if (!SlotsIntact()) {
				NoteWriterFailure("writer-source-slots");
				return false;
			}
			if (!CodeIntact()) {
				NoteWriterFailure("writer-source-code");
				return false;
			}
			if (!CreationDevice()) {
				NoteWriterFailure("writer-creation-device");
				return false;
			}
			auto& store = Registry();
			if (!store.Open()) {
				NoteWriterFailure("writer-registry-open");
				return false;
			}
			reportingStore.store(&store, std::memory_order_release);
			live.store(&store, std::memory_order_release);
			status.store("active");
			return true;
		} catch (...) {
			status.store("allocation");
			return false;
		}

	}

	void RevokeDevice() noexcept
	{
		if (!Requested())
			return;
		Detail::RevokeLayoutWitness();
		Store* store{};
		{
			std::scoped_lock lock(activation);
			store = live.exchange(nullptr, std::memory_order_acq_rel);
			revoked = true;
			status.store("writer-authority-revoked");
		}
		if (store)
			store->Close();
	}

	void ObserveMapWrite(ID3D11Resource* resource) noexcept
	{
		if (auto* store = live.load(std::memory_order_acquire))
			store->Write(resource);
	}

	Snapshot Acquire(const void* renderer, bool* negative) noexcept
	{
		if (negative)
			*negative = false;
		const auto* store = live.load(std::memory_order_acquire);
		return renderer && store && store->HasEntries() ? store->Acquire(renderer, negative) : Snapshot{};
	}

	DropMatch RecentDrop(std::uintptr_t key, Mesh mesh) noexcept
	{
		auto* ledger = history.load(std::memory_order_acquire);
		if (!ledger)
			return DropMatch::Off;
		return ledger->Compare(key, mesh, [=](DropDescription& d) noexcept { return DescribeDrop(key, mesh, d); });
	}

	SourceId IdentifyCpuDraw(const DrawWitness& draw) noexcept
	{
		const auto* store = live.load(std::memory_order_acquire);
		return store && store->HasEntries() && SlotsIntact() && Detail::ActiveContextIntact() ?
		       store->IdentifyCpuDraw(draw) : SourceId{};
	}

	std::uint64_t CpuSourceEpoch() noexcept
	{
		const auto* store = live.load(std::memory_order_acquire);
		return store && !finalDrop.Lost() ? store->Epoch() : 0;
	}

	bool ValidateDraw(const Snapshot& snapshot, const DrawWitness& draw, const UtilityQueryObserver::DrawGuard& guard) noexcept
	{
		const auto* store = live.load(std::memory_order_acquire);
		return store && guard.Safe() && SlotsIntact() && Detail::ActiveContextIntact() && store->Current(snapshot, draw);
	}

	Report Read() noexcept
	{
		const auto* store = reportingStore.load(std::memory_order_acquire);
		const auto current = store ? store->Read() : StoreReport{};
		Report report{ status.load(), current.epoch, eligibleCreates.load(), rejectedCreates.load(),
			current.published, current.retired, current.written, current.capped, current.aliases,
			current.entries, current.leasedBytes, current.leasedSources };
		report.byteCapped = current.byteCapped;
		report.countCapped = current.countCapped;
		report.serialCapped = current.serialCapped;
		report.positionScratchMiss = positionScratchMiss.load(std::memory_order_relaxed);
		report.compactPositions = CompactPositionsRequested();
		report.payloadLimit = PayloadLimit();
		report.wideStride = wideStride.load(std::memory_order_relaxed);
		for (std::size_t i = 0; i < outcomes.size(); ++i)
			report.enrollment[i] = outcomes[i].load(std::memory_order_relaxed);
		if (finalDrop.Lost()) {
			report.status = "final-drop-authority-lost";
			report.epoch = 0;
		}
		return report;
	}
}
