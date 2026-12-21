#include "UtilityPreview.h"

#include "FramePipeline/Residency/GeometryAtlas.h"
#include "FramePipeline/Sources/StaticSources.h"
#include "OrdinaryFast.h"
#include "UtilityIdentity.h"
#include "UtilityBeforeRelay.h"
#include "UtilityPassLoop.h"
#include "UtilityPreviewMath.h"
#include "UtilityWorldCapture.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <filesystem>
#include <memory>
#include <new>
#include <optional>

namespace FramePipeline::Owners
{
	namespace
	{
		using Address = std::uintptr_t;
		using Call = bool (*)(RE::BSBatchRenderer*, Word*, Word*, void*, Word);
		constexpr Address kCall = 0x12CCF4A;
		constexpr Address kDispatch = 0x1308030;
		constexpr Address kPassLoop = 0x13082C0;
		constexpr Address kSharedCall = 0x13082CE;
		constexpr Address kSetupReturn = 0x130892F;
		constexpr Address kRestoreReturn = 0x1308946;
		constexpr Address kUtilityTable = 0x18685B0;
		constexpr Address kShapeTable = 0x1766FF8;
		constexpr Address kOrigin = 0x302820C;
		constexpr Address kDirtyState = 0x3027EB0;
		constexpr Address kNativeVS = 0x30281F8;
		constexpr Address kNativePS = 0x3028200;
		constexpr Word kGlobalTechniqueBase = 0x2B;
		constexpr bool OrdinaryBucket(Word key) noexcept
		{
			// Utility keeps the raw technique while the no-PS path selects
			// a single position-only VS. Never coalesce global pass keys.
			return key >= kGlobalTechniqueBase &&
			       ((key - kGlobalTechniqueBase) & ~0x1Bu) == kTechnique;
		}
		static_assert(OrdinaryBucket(0x202B) && OrdinaryBucket(0x202D) &&
		              !OrdinaryBucket(0x202F) && !OrdinaryBucket(0x20C5));
		constexpr Word kBucketLimit = 256;
		constexpr Word kOwnersPerBucket = 2048;
		constexpr std::size_t kTrampoline = 14;

		Address image{}, installed{};
		Call original{};
		const char* status = "disabled";
		std::atomic<Serial> nextBucket{};

		struct PreserveObserverState
		{
			Word mxcsr{ _mm_getcsr() };
			DWORD lastError{ ::GetLastError() };
			~PreserveObserverState()
			{
				::SetLastError(lastError);
				_mm_setcsr(mxcsr);
			}
		};

		template <class T>
		bool Read(Address address, T& out) noexcept
		{
			constexpr Address end = 0x00007FFFFFFFFFFFull;
			SIZE_T bytes{};
			return address >= 0x10000 && address <= end - sizeof(out) &&
			       ::ReadProcessMemory(::GetCurrentProcess(), reinterpret_cast<const void*>(address),
			           &out, sizeof(out), &bytes) && bytes == sizeof(out);
		}

		Address CallTarget(Address rva) noexcept
		{
			std::array<std::uint8_t, 5> code{};
			std::int32_t displacement{};
			if (!Read(image + rva, code) || code.front() != 0xE8)
				return 0;
			std::memcpy(&displacement, code.data() + 1, sizeof(displacement));
			return image + rva + code.size() + displacement;
		}

		template <Address A, Address B, Address WatchedCall = 0, bool MaskHint = false>
		bool Bytes(std::uint64_t expected) noexcept
		{
			std::array<std::uint8_t, B - A> code{};
			if (!Read(image + A, code))
				return false;
			if constexpr (WatchedCall)
				std::fill_n(code.begin() + WatchedCall - A + 1, 4, 0);
			if constexpr (MaskHint)
				std::fill_n(code.begin() + kPassLoop - A, StockPassLoop.size(), 0);
			std::uint64_t hash = 14695981039346656037ull;
			for (const auto byte : code)
				hash = (hash ^ byte) * 1099511628211ull;
			return hash == expected;
		}

		bool NativeSites() noexcept
		{
			return Bytes<0x12CCF30, 0x12CCF59, kCall>(0x1E867D40884694FEull) &&
			       Bytes<kDispatch, 0x13083A1, kSharedCall, true>(0x22EB7741C4D6ED2Bull) &&
			       OrdinaryFast::Intact();
		}

		struct Loop
		{
			Address stub{}, callback{};
			bool before{};
			explicit operator bool() const noexcept { return stub != 0; }
			bool operator==(const Loop&) const = default;
		};

		Loop PassLoop() noexcept
		{
			std::array<std::uint8_t, StockPassLoop.size()> path{};
			const Address site = image + kPassLoop;
			if (!Read(site, path))
				return {};
			if (path == StockPassLoop)
				return { site, 0 };
			if (path[0] != 0xFF || path[1] != 0x25 || path[6] != StockPassLoop[6])
				return {};
			std::int32_t displacement{};
			std::memcpy(&displacement, path.data() + 2, sizeof(displacement));
			Address stub{};
			HintStub code{};
			if (!Read(site + 6 + displacement, stub) || !Read(stub, code))
				return {};
			Address callback = HintCallback(code, site + StockPassLoop.size());
			const auto module = ::GetModuleHandleW(L"SkyrimRenderOptimizations.dll");
			bool before = false;
			if (!callback && module) {
				UtilityBeforeRelay::Code observe{};
				const auto endpoint = ::GetProcAddress(module, "SRO_OrderedUtilityObserveV1");
				if (!endpoint || !Read(stub, observe))
					return {};
				callback = UtilityBeforeRelay::Match(observe, site + StockPassLoop.size());
				if (callback != reinterpret_cast<Address>(endpoint))
					return {};
				before = true;
			}
			MEMORY_BASIC_INFORMATION info{};
			if (!module || !callback || !::VirtualQuery(reinterpret_cast<const void*>(callback), &info, sizeof(info)) ||
			    info.AllocationBase != module || info.Type != MEM_IMAGE || info.State != MEM_COMMIT ||
			    (info.Protect & PAGE_GUARD))
				return {};
			const auto protection = info.Protect & 0xFF;
			if (protection != PAGE_EXECUTE_READ && protection != PAGE_EXECUTE_READWRITE &&
			    protection != PAGE_EXECUTE_WRITECOPY)
				return {};
			return { stub, callback, before };
		}

		struct BatchHeader
		{
			Address groups;
			Word groupCapacity, pad0, groupCount, pad1, pad2[3], mapCapacity;
			Address pad3, sentinel, pad4, cells;
		};
		struct Cell
		{
			Word key, group;
			Address next;
		};
		struct Group
		{
			std::array<Address, 5> heads;
			Word valid;
			Word padding;
		};
		struct Pass
		{
			Address shader, property, geometry;
			Word technique, hints;
			Address lighting, propertyNext, successor;
			bool operator==(const Pass&) const = default;
		};

		static_assert(offsetof(BatchHeader, groupCount) == 0x10 && offsetof(BatchHeader, cells) == 0x40);
		static_assert(sizeof(Cell) == 0x10 && sizeof(Group) == 0x30 && offsetof(Group, valid) == 0x28);
		static_assert(sizeof(Pass) == 0x38 && offsetof(Pass, successor) == 0x30);

		bool Head(Address batch, Word key, Address index, Address& head) noexcept
		{
			BatchHeader map{};
			Word lane{};
			if (!batch || !Read(index, lane) || lane >= 5 || !Read(batch + 8, map) ||
			    !map.groups || !map.cells || !map.sentinel || map.groupCount > map.groupCapacity ||
			    map.groupCapacity > (1u << 20u) || !std::has_single_bit(map.mapCapacity) || map.mapCapacity > (1u << 20u))
				return false;
			auto cellAddress = map.cells + sizeof(Cell) * (key & (map.mapCapacity - 1));
			for (Word visited = 0; visited < 16; ++visited) {
				if (cellAddress == map.sentinel || cellAddress < map.cells ||
				    (cellAddress - map.cells) % sizeof(Cell) ||
				    (cellAddress - map.cells) / sizeof(Cell) >= map.mapCapacity)
					return false;
				Cell cell{};
				if (!Read(cellAddress, cell) || !cell.next)
					return false;
				if (cell.key == key) {
					Group group{};
					if (cell.group >= map.groupCount || !Read(map.groups + sizeof(Group) * cell.group, group))
						return false;
					head = group.heads[lane];
					return bool(head) == bool(group.valid & (1u << lane));
				}
				cellAddress = cell.next;
			}
			return false;
		}

		struct Geometry
		{
			RawWorld world{};
			Address renderer{}, alpha{};
			Sources::Mesh mesh{};
			bool operator==(const Geometry&) const = default;
		};

		bool ReadGeometry(Address address, Geometry& geometry) noexcept
		{
			// Pinned SE BSTriShape, one checked read of the fixed-size prefix.
			std::array<std::byte, 0x15C> bytes{};
			if (!Read(address, bytes))
				return false;
			const auto at = [&]<class T>(std::size_t offset, T& value) noexcept {
				std::memcpy(&value, bytes.data() + offset, sizeof(value));
			};
			Address table{}, skin{};
			std::uint16_t triangles{}, vertices{};
			at(0, table);
			at(0x120, geometry.alpha);
			at(0x130, skin);
			at(0x138, geometry.renderer);
			if (table != image + kShapeTable || skin || !geometry.renderer ||
			    (std::to_integer<Word>(bytes[0x109]) & 8) || bytes[0x150] != std::byte{ 3 })
				return false;
			at(0x7C, geometry.world);
			at(0x148, geometry.mesh.descriptor);
			at(0x158, triangles);
			at(0x15A, vertices);
			geometry.mesh.indexCount = 3u * triangles;
			geometry.mesh.vertexCount = vertices;
			return true;
		}

		struct Candidate
		{
			Address address{};
			Pass pass{};
			Geometry geometry{};
			Sources::SourceId source{};
			Address material{};
			Word prediction{ kMissing };
			bool shape{}, quiet{}, exactSetup{}, quietAtSetup{}, seenDraw{}, exactEarlyProxy{}, iaOnlyDirty{};
		};

		struct Bucket
		{
			Serial serial{}, depth{}, shader{};
			Word first{}, cursor{}, live{ kMissing }, previous{ kMissing }, flags{}, controls{}, firstPrediction{}, key{};
			BeforeObserve::Pair before;
			BeforeObserve::Counts* beforeCounts{};
			std::uint64_t beforeLimit{};
			Word beforeAlpha{}, beforeCursor{}, beforeTail{};
			bool beforeSettled{};
			WorldOrigin origin{};
			Address previousBuffer{}, previousShader{};
			Serial previousWrite{};
			std::uint64_t previousDescriptor{}, previousLayout{};
			bool previousLayoutKnown{};
			bool invalid{}, clipped{}, closedPrefix{}, open{};
		};

		struct Frame
		{
			SceneSnapshot predictions;
			std::array<Candidate, kMaxInstances> candidates;
			const Residency::Atlas* atlas{};
			PreviewCounts counts{};
			BeforeObserve::TargetCounts before202B{};
			std::array<Address, 2048> missingRenderers{};
			bool sourceWideStride{};
			Bucket bucket{};
			Loop loop{};
			Address sharedTarget{};
			Word used{};
			bool live{}, beforeEnabled{}, beforeStratified{};
		};
		thread_local std::unique_ptr<Frame> frame;
		thread_local const char* beginStatus{};

		void ObserveSourceMiss(Frame& out, const Geometry& geometry, bool hadReceipt) noexcept
		{
			auto& counts = out.counts;
			const auto mesh = geometry.mesh;
			const auto stride = mesh.Stride();
			if (hadReceipt)
				++counts.sourceMeshMismatch;
			else if (!(mesh.descriptor & (std::uint64_t{ 1 } << 44)))
				++counts.sourcePositionMissing;
			else if (stride < 16 || (!out.sourceWideStride && stride != 28 && stride != 32 && stride != 40))
				++counts.sourceStrideUnsupported;
			else if (mesh.vertexCount < 3 || mesh.vertexCount > 65535 ||
			         mesh.indexCount < 3 || mesh.indexCount > 3u * 65535 || mesh.indexCount % 3)
				++counts.sourceCountsUnsupported;
			else if (mesh.Bytes() > Sources::MaxMeshBytes)
				++counts.sourceMeshOversize;
			else {
				++counts.sourceQualifiedMissing;
				switch (Sources::RecentDrop(geometry.renderer, mesh)) {
				case Sources::DropMatch::Unseen: ++counts.dropUnseen; break;
				case Sources::DropMatch::Shared: ++counts.dropShared; break;
				case Sources::DropMatch::Single: ++counts.dropSingle; break;
				case Sources::DropMatch::MeshChanged: ++counts.dropMesh; break;
				case Sources::DropMatch::BuffersChanged: ++counts.dropBuffers; break;
				case Sources::DropMatch::ReadFailed: ++counts.dropUnavailable; break;
				case Sources::DropMatch::Off: break;
				}
				counts.sourceMissingWithin6144 += mesh.indexCount <= 6144;
				counts.sourceMissingWithin12288 += mesh.indexCount <= 12288;
			}
			// Count approximate diagnostic reach within this observer frame only.
			// A repeated renderer address is one observation, not an authority receipt.
			const auto key = geometry.renderer;
			const auto mask = out.missingRenderers.size() - 1;
			const auto first = ((key >> 4) ^ (key >> 11) ^ (key >> 19)) & mask;
			for (std::size_t offset = 0; offset < 8; ++offset) {
				auto& prior = out.missingRenderers[(first + offset) & mask];
				if (prior == key)
					return;
				if (!prior) {
					prior = key;
					++counts.sourceMissingDistinct;
					return;
				}
			}
			++counts.sourceMissingDistinctClipped;
		}

		bool Preview(Frame& out, Address head) noexcept
		{
			auto& b = out.bucket;
			if (!Read(image + kOrigin, b.origin))
				return false;
			b.controls = PreviewControls();
			b.shader = UtilityIdentity::Ready() ? UtilityIdentity::Generation() : 0;
			Address anchor = head;
			Word distance{}, span = 1;
			while (head) {
				if (out.used == out.candidates.size() || out.used - b.first == kOwnersPerBucket) {
					++out.counts.clipped;
					b.clipped = true;
					return true;
				}
				auto& row = out.candidates[out.used++];
				row = { .address = head };
				if (!Read(head, row.pass))
					return false;
				++out.counts.slots;
				Address table{};
				row.shape = row.pass.technique == b.key && Read(row.pass.shader, table) && table == image + kUtilityTable &&
				            ReadGeometry(row.pass.geometry, row.geometry);
				if (row.shape) {
					++out.counts.shape;
					row.quiet = !row.geometry.alpha && !(b.flags & 4) &&
					            (row.pass.hints & 0xFF) != 0xA && row.pass.property &&
					            Read(row.pass.property + 0x78, row.material);
					if (row.quiet) {
						++out.counts.quietEntries;
						if (out.used - b.first > 1) {
							const auto& previous = out.candidates[out.used - 2];
							if (previous.quiet && previous.material == row.material)
								++out.counts.sameMaterialEdges;
						}
					}
					const auto source = Sources::Acquire(reinterpret_cast<const void*>(row.geometry.renderer));
					if (source && source->mesh == row.geometry.mesh) {
						++out.counts.source;
						row.source = source->id;
						const auto slice = out.atlas ? out.atlas->Lookup(row.source) : std::nullopt;
						if (slice) {
							++out.counts.knownResident;
							RenderProxy proxy{};
							proxy.slice = *slice;
							proxy.material = { b.shader, kTechnique };
							proxy.origin = b.origin;
							std::copy_n(row.geometry.world.begin() + 9, 3, proxy.absolute.begin());
							proxy.depthEpoch = b.depth;
							proxy.bucket = b.serial;
							proxy.ordinal = out.used;
							proxy.canRebase = true;
							if (b.shader && out.predictions.stamp.Valid() &&
							    PreviewWorld(row.geometry.world, b.origin, b.controls, proxy.world) &&
							    out.predictions.Append(proxy))
								row.prediction = out.predictions.count - 1;
						}
					} else {
						ObserveSourceMiss(out, row.geometry, static_cast<bool>(source));
					}
				}

				head = row.pass.successor;
				if (head && head == anchor)
					return false;
				if (++distance == span) {
					anchor = head;
					span *= 2;
					distance = 0;
				}
			}
			return true;
		}

		bool BeforeStratifiedRequested() noexcept
		{
			static const bool requested = []() noexcept {
				try {
					std::error_code error;
					return std::filesystem::is_regular_file(
						"Data/SKSE/Plugins/CommunityShaders/FramePipelineUtilityBefore202B.observe", error);
				} catch (...) {
					return false;
				}
			}();
			return requested;
		}

		void ObserveTargetQuietDenial(BeforeObserve::TargetCounts& target, Word flags,
			const Candidate& head, const Candidate& tail) noexcept
		{
			const auto rowDenial = [&](const Candidate& row) noexcept {
				return BeforeObserve::RowDenial(row.shape, row.geometry.alpha != 0,
					flags, row.pass.hints, row.pass.property != 0);
			};
			if (!head.quiet) {
				++target.rejectedHead;
				target.Reject(rowDenial(head));
			} else if (!tail.quiet) {
				++target.rejectedTail;
				target.Reject(rowDenial(tail));
			} else {
				target.Reject(head.pass.shader != tail.pass.shader ? BeforeObserve::QuietReason::ShaderMismatch :
				                                                       BeforeObserve::QuietReason::MaterialMismatch);
			}
		}

		bool BucketThunk(RE::BSBatchRenderer* batch, Word* key, Word* index, void* opaque, Word flags)
		{
			const auto depth = UtilityWorldCapture::thread.depthEpoch;
			auto* out = frame.get();
			if (!out || !out->live || !depth)
				return original(batch, key, index, opaque, flags);
			if (out->bucket.open) {
				out->bucket.invalid = true;
				++out->counts.nested;
				return original(batch, key, index, opaque, flags);
			}
			Word technique{};
			const bool ordinary = [&]() noexcept {
				const PreserveObserverState preserve;
				return Read(reinterpret_cast<Address>(key), technique) && OrdinaryBucket(technique);
			}();
			if (!ordinary)
				return original(batch, key, index, opaque, flags);
			const bool beforeTarget = out->beforeStratified && technique == BeforeObserve::kTargetTechnique;
			if (out->counts.buckets == kBucketLimit) {
				++out->counts.clipped;
				if (beforeTarget)
					++out->before202B.clippedBuckets;
				return original(batch, key, index, opaque, flags);
			}
			++out->counts.buckets;
			auto& bucket = out->bucket;
			bucket = {
				.serial = nextBucket.fetch_add(1, std::memory_order_relaxed) + 1,
				.depth = depth, .first = out->used, .cursor = out->used,
				.flags = flags, .firstPrediction = out->predictions.count, .key = technique,
				.beforeCursor = out->used, .open = true
			};
			if (out->beforeEnabled) {
				bucket.beforeCounts = beforeTarget ? &out->before202B.pairs : &out->counts.before;
				bucket.beforeLimit = beforeTarget ? BeforeObserve::kTargetSamplesPerScope : BeforeObserve::kSamplesPerScope;
				if (beforeTarget)
					++out->before202B.buckets;
			}
			Address head{};
			{
				const PreserveObserverState preserve;
				if (!Head(reinterpret_cast<Address>(batch), technique, reinterpret_cast<Address>(index), head) ||
				    (head && !Preview(*out, head))) {
					bucket.invalid = true;
					++out->counts.denied;
				} else if (!head) {
					++out->counts.empty;
				}
			}
			const auto close = SKSE::stl::scope_exit([&]() noexcept {
				const PreserveObserverState preserve;
				if (bucket.live != kMissing || bucket.cursor != out->used ||
				    CallTarget(kSharedCall) != out->sharedTarget)
					bucket.invalid = true;
				if (bucket.invalid) {
					++out->counts.unresolved;
					out->predictions.count = bucket.firstPrediction;
				}
				if (bucket.beforeCounts)
					bucket.before.Close(*bucket.beforeCounts);
				bucket.open = false;
			});
			return original(batch, key, index, opaque, flags);
		}

		bool TrampolineIntact() noexcept
		{
			if (!installed || CallTarget(kCall) != installed)
				return false;
			const auto thunk = reinterpret_cast<Address>(&BucketThunk);
			if (installed == thunk)
				return true;
			std::array<std::uint8_t, 6> branch{};
			Address destination{};
			return Read(installed, branch) && branch == std::array<std::uint8_t, 6>{ 0xFF, 0x25, 0, 0, 0, 0 } &&
			       Read(installed + branch.size(), destination) && destination == thunk;
		}
	}

	bool Requested() noexcept
	{
		static const bool requested = [] {
			std::error_code error;
			return std::filesystem::is_regular_file(
				"Data/SKSE/Plugins/CommunityShaders/FramePipelineUtilityOwners.enable", error);
		}();
		return requested;
	}

	std::size_t Reserve() noexcept
	{
		return Requested() && REL::Module::get().version() == SKSE::RUNTIME_SSE_1_5_97 ? kTrampoline : 0;
	}

	bool Install() noexcept
	{
		if (!Requested())
			return false;
		if (installed)
			return TrampolineIntact();
		if (!Reserve()) {
			status = "runtime";
			return false;
		}
		image = REL::Module::get().base();
		const auto& trampoline = SKSE::GetTrampoline();
		if (!NativeSites() || !PassLoop() || CallTarget(kCall) != image + kDispatch ||
		    trampoline.free_size() < kTrampoline) {
			status = "native-sites";
			return false;
		}
		if (!CallTarget(kSharedCall)) {
			status = "shared-target";
			return false;
		}
		original = reinterpret_cast<Call>(image + kDispatch);
		(void)SKSE::GetTrampoline().write_call<5>(image + kCall, BucketThunk);
		installed = CallTarget(kCall);
		const bool intact = TrampolineIntact();
		status = intact ? "installed" : "branch";
		return intact;
	}

	void BeginFrame(SceneGeneration generation, const Residency::Atlas* atlas, bool observeBefore) noexcept
	{
		if (!installed)
			return;
		if (frame && frame->bucket.open) {
			beginStatus = "nested-frame";
			return;
		}
		const PreserveObserverState preserve;
		if (frame) {
			frame->live = false;
			frame->atlas = nullptr;
		}
		beginStatus = "missing-frame-generation";
		if (!generation.frame || !generation.scene)
			return;
		beginStatus = "native-sites-changed";
		if (!TrampolineIntact() || !NativeSites())
			return;
		const auto sharedNow = CallTarget(kSharedCall);
		const auto loopNow = PassLoop();
		beginStatus = "shared-target-changed";
		if (!sharedNow)
			return;
		beginStatus = "unsupported-pass-loop";
		if (!loopNow)
			return;
		beginStatus = "allocation";
		if (!frame)
			frame.reset(new (std::nothrow) Frame);
		if (!frame)
			return;
		frame->live = true;
		frame->atlas = atlas;
		frame->sharedTarget = sharedNow;
		frame->loop = loopNow;
		frame->counts = {};
		frame->beforeEnabled = observeBefore && loopNow.before;
		frame->beforeStratified = frame->beforeEnabled && BeforeStratifiedRequested();
		if (frame->beforeEnabled)
			++frame->counts.before.scopes;
		if (frame->beforeStratified) {
			frame->before202B = {};
			++frame->before202B.pairs.scopes;
		}
		frame->missingRenderers.fill(0);
		frame->sourceWideStride = Sources::Read().wideStride;
		frame->used = 0;
		frame->predictions.Begin(generation);
		beginStatus = "armed";
	}

	PreviewReport EndFrame() noexcept
	{
		if (!frame || !frame->live || frame->bucket.open)
			return { .status = beginStatus ? beginStatus : status };
		const PreserveObserverState preserve;
		frame->live = false;
		frame->atlas = nullptr;
		if (!TrampolineIntact() || !NativeSites() || PassLoop() != frame->loop ||
		    CallTarget(kSharedCall) != frame->sharedTarget) {
			frame->predictions.count = 0;
			frame->counts.before = {};
			return { .counts = frame->counts, .status = "provider-changed" };
		}
		beginStatus = "closed";
		const auto* target = frame->beforeStratified ? &frame->before202B : nullptr;
		if (!frame->counts.buckets)
			return { &frame->predictions, frame->counts, "no-ordinary-bucket", target };
		const char* route = frame->loop.before ? "observed-sro-before" : frame->loop.callback ? "observed-sro-hints" : "observed";
		return { &frame->predictions, frame->counts, route, target };
	}

	bool BeforeSettled(Word technique, Word alpha, const Candidate& row) noexcept
	{
		Word nativeTechnique{}, savedCull{};
		Address shader{}, material{}, vs{}, ps{};
		return technique == 0x202B && alpha == 0 &&
		       Read(image + 0x3283BA4, nativeTechnique) && nativeTechnique == technique &&
		       Read(image + 0x3283BA8, shader) && shader == row.pass.shader &&
		       Read(image + 0x3490BB0, material) && material == row.material &&
		       Read(image + 0x1E10660, savedCull) && savedCull == 0xD &&
		       Read(image + kNativeVS, vs) && vs && Read(image + kNativePS, ps) && !ps;
	}

	void ObserveBefore(const RE::BSRenderPass* pass, Word technique, Word alpha, Word flags) noexcept
	{
		auto* out = frame.get();
		if (!out || !out->live || !out->bucket.open || !out->bucket.beforeCounts)
			return;
		const PreserveObserverState preserve;
		auto& bucket = out->bucket;
		auto& n = *bucket.beforeCounts;
		++n.raw;
		const auto address = reinterpret_cast<Address>(pass);
		const bool call = !bucket.invalid && !bucket.closedPrefix &&
		                  UtilityWorldCapture::thread.depthEpoch == bucket.depth &&
		                  technique == bucket.key && flags == bucket.flags && alpha <= 1;
		if (bucket.before.Enter(address, call && alpha == bucket.beforeAlpha, n)) {
			if (bucket.beforeSettled && !BeforeSettled(technique, alpha, out->candidates[bucket.beforeTail])) {
				++n.settledLostAtSecond;
				bucket.beforeSettled = false;
			}
			return;
		}
		if (!call || bucket.live != kMissing) {
			++n.callMismatch;
			return;
		}
		auto slot = std::max(bucket.cursor, bucket.beforeCursor);
		while (slot < out->used && out->candidates[slot].address != address)
			++slot;
		bucket.beforeCursor = slot;
		if (slot == out->used) {
			++n.outsidePrefix;
			return;
		}
		const auto& head = out->candidates[slot];
		if (!head.pass.successor) {
			++n.noSuccessor;
			return;
		}
		if (slot + 1 >= out->used || out->candidates[slot + 1].address != head.pass.successor) {
			++n.outsidePrefix;
			return;
		}
		const auto& tail = out->candidates[slot + 1];
		if (!head.quiet || !tail.quiet || head.material != tail.material || head.pass.shader != tail.pass.shader) {
			++n.unquiet;
			if (bucket.beforeLimit == BeforeObserve::kTargetSamplesPerScope)
				ObserveTargetQuietDenial(out->before202B, bucket.flags, head, tail);
			return;
		}
		if (!head.source || !tail.source) {
			++n.missingSource;
			return;
		}
		if (!out->atlas || head.prediction == kMissing || tail.prediction == kMissing) {
			++n.missingResident;
			return;
		}
		if (n.sampled >= bucket.beforeLimit) {
			++n.budgetExhausted;
			return;
		}
		++n.sampled;
		WorldOrigin origin{};
		const auto unchanged = [&](const Candidate& row) noexcept {
			Pass live{};
			Geometry geometry{};
			Address material{};
			if (!Read(row.address, live) || live != row.pass ||
			    !ReadGeometry(live.geometry, geometry) || geometry != row.geometry ||
			    !Read(live.property + 0x78, material) || material != row.material)
				return false;
			const auto source = Sources::Acquire(reinterpret_cast<const void*>(geometry.renderer));
			const auto slice = out->atlas->Lookup(row.source);
			return source && source->id == row.source && source->mesh == row.geometry.mesh &&
			       slice && *slice == out->predictions.rows[row.prediction].slice;
		};
		if (!Read(image + kOrigin, origin) || origin != bucket.origin || PreviewControls() != bucket.controls ||
		    !UtilityIdentity::Ready() || UtilityIdentity::Generation() != bucket.shader || !unchanged(head) || !unchanged(tail)) {
			++n.changedBefore;
			return;
		}
		bucket.beforeAlpha = alpha;
		bucket.beforeTail = slot + 1;
		bucket.beforeSettled = BeforeSettled(technique, alpha, head);
		n.settledReady += bucket.beforeSettled;
		bucket.before.Start(head.address, tail.address, n);
		n.alphaOnReady += alpha != 0;
		n.key202BReady += technique == 0x202B;
	}

	void Setup(const RE::BSShader* shader, const RE::BSRenderPass* pass,
		Word renderFlags, const void* returnPC) noexcept
	{
		auto* out = frame.get();
		if (!out || !out->live || !out->bucket.open || out->bucket.invalid || out->bucket.closedPrefix)
			return;
		const PreserveObserverState preserve;
		auto& bucket = out->bucket;
		++out->counts.setup;
		const auto address = reinterpret_cast<Address>(pass);
		if (bucket.live != kMissing || reinterpret_cast<Address>(returnPC) != image + kSetupReturn ||
		    renderFlags != bucket.flags || UtilityWorldCapture::thread.depthEpoch != bucket.depth) {
			bucket.invalid = true;
			return;
		}
		while (bucket.cursor < out->used && out->candidates[bucket.cursor].address != address)
			++bucket.cursor;
		if (bucket.cursor == out->used) {
			bucket.closedPrefix = bucket.clipped;
			bucket.invalid = !bucket.clipped;
			return;
		}
		const auto slot = bucket.cursor++;
		auto& row = out->candidates[slot];
		Pass live{};
		if (!Read(address, live) || live != row.pass || live.shader != reinterpret_cast<Address>(shader)) {
			bucket.invalid = true;
			return;
		}
		bucket.live = slot;
		if (bucket.beforeCounts)
			bucket.before.Setup(address, *bucket.beforeCounts);
		Geometry geometry{};
		Word technique{};
		WorldOrigin origin{};
		Address material{};
		row.exactSetup = row.shape && Read(live.shader + 0x90, technique) && technique == bucket.key - kGlobalTechniqueBase &&
		                 ReadGeometry(live.geometry, geometry) && geometry == row.geometry &&
		                 Read(image + kOrigin, origin) && origin == bucket.origin &&
		                 PreviewControls() == bucket.controls;
		row.quietAtSetup = row.exactSetup && row.quiet &&
		                   Read(live.property + 0x78, material) && row.material == material;
		if (row.quietAtSetup) {
			// D6BFE0 can add bits 10/11 before D705B0. The remaining five
			// masks are independently visited even when the main word is zero.
			std::array<Word, 6> dirty{};
			row.iaOnlyDirty = Read(image + kDirtyState, dirty) && !(dirty[0] & ~0xC00u) &&
			                  std::all_of(dirty.begin() + 1, dirty.end(), [](Word bits) { return !bits; });
			if (row.iaOnlyDirty)
				++out->counts.iaOnlyDirty;
		}
		if (row.exactSetup) {
			++out->counts.matching;
			Address vs{}, ps{}, materialBuffer{};
			if (Read(image + kNativeVS, vs) && vs && Read(image + kNativePS, ps) && !ps &&
			    Read(vs + 0x28, materialBuffer)) {
				if (materialBuffer)
					++out->counts.materialBufferPresent;
				else
					++out->counts.materialBufferAbsent;
			}
		} else {
			++out->counts.changed;
		}
	}

	void Restored(const RE::BSRenderPass* pass, const void* returnPC) noexcept
	{
		auto* out = frame.get();
		if (!out || !out->live || !out->bucket.open || out->bucket.invalid || out->bucket.closedPrefix)
			return;
		auto& bucket = out->bucket;
		if (bucket.live == kMissing || out->candidates[bucket.live].address != reinterpret_cast<Address>(pass) ||
		    reinterpret_cast<Address>(returnPC) != image + kRestoreReturn) {
			bucket.invalid = true;
			return;
		}
		if (bucket.beforeCounts) {
			auto& n = *bucket.beforeCounts;
			const auto joined = n.joined;
			const auto iaJoined = n.iaOnlyJoined;
			bucket.before.Restored(reinterpret_cast<Address>(pass), n);
			if (n.joined != joined) {
				n.alphaOffJoined += bucket.beforeAlpha == 0;
				n.key202BJoined += bucket.key == BeforeObserve::kTargetTechnique;
				n.settledJoined += bucket.beforeSettled;
				n.settledIaOnlyJoined += bucket.beforeSettled && iaJoined != n.iaOnlyJoined;
			}
		}
		bucket.live = kMissing;
	}

	Serial Confirm(const RenderProxy& proxy, const UtilityWorldCapture::Pending& native, Word* ownerOrdinal) noexcept
	{
		if (ownerOrdinal)
			*ownerOrdinal = 0;
		auto* out = frame.get();
		if (!out || !out->live || !out->bucket.open || out->bucket.invalid || out->bucket.live == kMissing)
			return 0;
		const PreserveObserverState preserve;
		auto& bucket = out->bucket;
		auto& row = out->candidates[bucket.live];
		if (row.seenDraw || row.address != reinterpret_cast<Address>(native.pass) ||
		    row.pass.geometry != reinterpret_cast<Address>(native.geometry) ||
		    native.depthEpoch != bucket.depth || proxy.depthEpoch != bucket.depth ||
		    !native.receipt || !proxy.ordinal) {
			++out->counts.unmatched;
			bucket.invalid = true;
			return 0;
		}
		row.seenDraw = true;
		++out->counts.confirmed;
		if (row.source && row.source == proxy.slice.source && row.geometry.renderer == reinterpret_cast<Address>(native.rendererData))
			++out->counts.earlySource;
		else if (!row.source && proxy.slice.source)
			++out->counts.lateSource;
		if (row.prediction != kMissing) {
			const auto& predicted = out->predictions.rows[row.prediction];
			if (predicted.slice == proxy.slice)
				++out->counts.earlyResident;
		} else if (proxy.slice) {
			++out->counts.lateResident;
		}
		World predicted{};
		WorldOrigin origin{};
		const bool exact = row.exactSetup && Read(image + kOrigin, origin) && origin == bucket.origin &&
		                   PreviewWorld(row.geometry.world, bucket.origin, bucket.controls, predicted) &&
		                   predicted == native.words && predicted == proxy.world;
		if (exact) {
			++out->counts.exactWorld;
			const auto worldBuffer = reinterpret_cast<Address>(native.worldBuffer);
			const auto nativeShader = reinterpret_cast<Address>(native.nativeVS);
			std::uint64_t descriptor{}, mask{};
			const bool knownLayout = Read(reinterpret_cast<Address>(native.rendererData) + 0x10, descriptor) &&
			                         Read(nativeShader + 0x48, mask);
			const auto layout = descriptor & mask;
			if (row.prediction != kMissing) {
				const auto& early = out->predictions.rows[row.prediction];
				row.exactEarlyProxy = early.slice == proxy.slice && early.material == proxy.material &&
				                      proxy.canRebase && early.origin == proxy.origin &&
				                      early.absolute == proxy.absolute;
				if (row.exactEarlyProxy)
					++out->counts.exactEarlyProxy;
			}
			if (bucket.previous != kMissing && bucket.previous + 1 == bucket.live) {
				++out->counts.verifiedEdges;
				const auto& previous = out->candidates[bucket.previous];
				const bool sameWorld = previous.geometry.world == row.geometry.world;
				if (sameWorld)
					++out->counts.repeatedWorld;
				if (worldBuffer && worldBuffer == bucket.previousBuffer) {
					++out->counts.sameWorldBufferEdges;
					if (native.writeEpoch > bucket.previousWrite && native.writeEpoch - bucket.previousWrite == 4) {
						++out->counts.consecutiveWorldWrites;
						if (sameWorld)
							++out->counts.sameWorldAdjacentTrackedWrites;
					}
				}
				if (knownLayout && bucket.previousLayoutKnown && nativeShader == bucket.previousShader &&
				    descriptor != bucket.previousDescriptor && layout == bucket.previousLayout)
					++out->counts.layoutAliasEdges;
				if (previous.quietAtSetup && row.quietAtSetup && previous.material == row.material)
					++out->counts.confirmedQuietEdges;
				if (previous.exactEarlyProxy && row.exactEarlyProxy)
					++out->counts.earlyProxyEdges;
				if (previous.iaOnlyDirty && row.iaOnlyDirty && previous.material == row.material)
					++out->counts.iaOnlyEdges;
			}
			bucket.previousBuffer = worldBuffer;
			bucket.previousWrite = native.writeEpoch;
			bucket.previousShader = nativeShader;
			bucket.previousDescriptor = descriptor;
			bucket.previousLayout = layout;
			bucket.previousLayoutKnown = knownLayout;
		}
		if (bucket.beforeCounts && bucket.before)
			bucket.before.Draw(row.address, proxy.ordinal, exact && row.exactEarlyProxy && row.quietAtSetup,
				row.iaOnlyDirty, *bucket.beforeCounts);
		bucket.previous = exact ? bucket.live : kMissing;
		if (ownerOrdinal)
			*ownerOrdinal = bucket.live - bucket.first + 1;
		return bucket.serial;
	}
}

extern "C" __declspec(dllexport) void CS_ObserveOrderedUtilityV1(
	const RE::BSRenderPass* pass, std::uint32_t technique, std::uint32_t alpha, std::uint32_t flags) noexcept
{
	FramePipeline::Owners::ObserveBefore(pass, technique, alpha, flags);
}
