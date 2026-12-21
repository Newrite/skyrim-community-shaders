#include "RigidLighting.h"
#include "MaterialProbe.h"
#include "ChildSchedule.h"
#include "SceneIndex.h"

#include "Deferred.h"
#include "FramePipeline/Lifecycle.h"
#include "FramePipeline/Publication.h"
#include "FramePipeline/Sources/StaticSources.h"
#include "Globals.h"
#include "State.h"
#include "Utils/VersionedRelocation.h"

#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <filesystem>
#include <utility>

namespace FramePipeline::Lighting
{
	namespace
	{
		using Context = ID3D11DeviceContext;
		using Exchange = Publication<RigidSnapshot, RigidPlan, PrepareRigid>;
		using WorldFn = void (*)(RE::NiCamera*, RE::BSShaderAccumulator*, Word);
		using SetupFn = void (*)(RE::BSRenderPass*, RE::BSShader*, bool, Word);
		using DrawFn = void (*)(RE::BSRenderPass*);
		using BatchFn = void (*)(RE::BSShaderAccumulator*, Word, Word, Word, std::int32_t);

		constexpr std::uintptr_t kWorldCall = 0x12E3F62, kWorld = 0x12C1600;
		constexpr std::uintptr_t kSetupCall = 0x130892A, kSetup = 0x1309F80;
		constexpr std::uintptr_t kDrawCall = 0x1308932, kDraw = 0x1307160;
		constexpr std::uintptr_t kIndexedCall = 0xD6C0BA, kIndexedReturn = 0xD6C0BD;
		constexpr std::uintptr_t kOrigin = 0x302820C, kPreviousOrigin = 0x3028218;
		constexpr std::uintptr_t kCurrentCamera = 0x31D0E68, kCurrentAccumulator = 0x31D0E20;
		constexpr std::size_t kTrampoline = 3 * 14, kChildTrampoline = 2 * 14;
		constexpr std::array<std::uintptr_t, 2> kChildCalls{ 0x12CADFA, 0x12CAE37 };
		constexpr std::uintptr_t kRenderBatches = 0x12CCE40, kBucketCall = 0x12CCF4A;
		constexpr auto kLeanMarker = L"Data/SKSE/Plugins/CommunityShaders/RigidLightingChildLean.enable";
		constexpr auto kSceneMarker = L"Data/SKSE/Plugins/CommunityShaders/RigidLightingSceneIndex.enable";
		constexpr auto kChildMarker = L"Data/SKSE/Plugins/CommunityShaders/RigidLightingChild.observe";
		constexpr Word kMaxWorlds = 120;
		constexpr Word kSetupLimit = 4096;
		constexpr Word kWideSceneLimit = 16384;
		constexpr auto kWideSceneMarker = L"Data/SKSE/Plugins/CommunityShaders/RigidLightingSceneWide.enable";
		constexpr Word kWorldFlags = 0x41, kWorldPreviousUsesCurrent = 0x10;
		constexpr Word kUnsupportedRaw = 0x3f000000u | 0x21c00u | (1u << 1) | (1u << 15) | (1u << 18);
		constexpr auto kMarker = LR"(Data\SKSE\Plugins\CommunityShaders\RigidLighting.observe)";
		constexpr auto kOtherOwner = LR"(Data\SKSE\Plugins\CommunityShaders\FramePipelineUtilityOwners.enable)";
		constexpr auto kOrdinarySetup = LR"(Data\SKSE\Plugins\CommunityShaders\FramePipelineOrdinarySetup.enable)";
		static_assert(sizeof(RE::NiTransform) == sizeof(Transform));

		struct Counters
		{
			std::atomic<Serial> worlds{}, published{}, noSlot{}, planHits{}, planMisses{};
			std::atomic<Serial> setups{}, indexed{}, observed{}, exact{}, early{}, earlyConfirmed{}, packed{}, resident{}, unsupported{}, limited{};
		} counts;

		struct SceneCounters
		{
			std::atomic<Serial> setupLimit{}, scanned{}, setupCapped{}, rowCapped{}, tailObservations{};
			std::atomic<Serial> worlds{}, observations{}, sealed{}, ready{}, missingSource{}, noSlot{};
			std::atomic<Serial> added{}, materialChanges{}, basisHits{}, retired{}, ambiguous{}, rejected{}, saturated{}, resets{};

			void Record(const SceneIndex::Result& result) noexcept
			{
				Serial add{}, change{};
				for (Word i = 0; i < result.count; ++i) {
					add += result.rows[i].change == SceneIndex::Change::Added;
					change += result.rows[i].change == SceneIndex::Change::SurfaceChanged;
				}
				ready.fetch_add(1, std::memory_order_relaxed);
				added.fetch_add(add, std::memory_order_relaxed);
				materialChanges.fetch_add(change, std::memory_order_relaxed);
				basisHits.fetch_add(result.basisHits, std::memory_order_relaxed);
				retired.fetch_add(result.retired, std::memory_order_relaxed);
				ambiguous.fetch_add(result.ambiguous, std::memory_order_relaxed);
				rejected.fetch_add(result.rejected, std::memory_order_relaxed);
				saturated.fetch_add(result.saturated, std::memory_order_relaxed);
				resets.fetch_add(result.reset, std::memory_order_relaxed);
			}
		} scenes;

		bool SceneRequested() noexcept
		{
			static const bool requested = []() noexcept {
				try {
					std::error_code error;
					return std::filesystem::is_regular_file(kSceneMarker, error);
				} catch (...) {
					return false;
				}
			}();
			return requested;
		}

		struct SceneCapture
		{
			SceneIndex::Exchange exchange;
			SceneIndex::Exchange::WriteLease writer;
			SceneIndex::Observation candidate;
			SceneIndex::Generation generation;
		};

		struct NativeRoots
		{
			RE::BSRenderPass* pass{};
			RE::BSGeometry* shape{};
			const RE::BSGraphics::TriShape* source{};
			const RE::BSShaderMaterial* material{};
			ID3D11Buffer* vb{};
			ID3D11Buffer* ib{};
			Serial vertexDesc{};
			Word stride{}, expectedIndices{}, raw{};

			friend bool operator==(const NativeRoots&, const NativeRoots&) = default;
		};

		struct Native : NativeRoots
		{
			Pose pose;
			Material scalar;
			Word ordinal{};

			friend bool operator==(const Native&, const Native&) = default;
		};

		/** A COM object receives a numeric serial while it remains pinned on this owner. */
		class Pins
		{
		public:
			enum Slot : Word { Vertex, Index, Layout, VS, PS, Texture0, Sampler0 = Texture0 + 4, SlotCount = Sampler0 + 4 };

		private:
			struct Entry
			{
				winrt::com_ptr<IUnknown> object;
				Serial id{}, frame{};
			};
			static constexpr std::size_t kBuckets = 4096;
			static constexpr std::size_t kMaxProbe = 16;
			std::array<Entry, kBuckets> table;
			std::array<std::size_t, SlotCount> hints{};
			Serial next{};

			static std::size_t Home(const IUnknown* value) noexcept
			{
				const auto key = reinterpret_cast<std::uintptr_t>(value);
				return ((key >> 4) ^ (key >> 16) ^ (key >> 28)) & (kBuckets - 1);
			}

		public:
			void Age(Serial frame, bool reset) noexcept
			{
				for (auto& entry : table)
					if (entry.object && (reset || entry.frame < frame - 1))
						entry = {};
			}

			[[nodiscard]] Serial Token(IUnknown* value, Serial frame, Slot slot, Child::LeanCounts* lean) noexcept
			{
				if (!value)
					return 0;
				auto& hint = hints[slot];
				if (lean && hint && table[hint - 1].object.get() == value) {
					auto& hit = table[hint - 1];
					hit.frame = frame;
					++lean->tokenHintHits;
					return hit.id;
				}
				const auto home = Home(value);
				Entry* open{};
				for (std::size_t i = 0; i < kMaxProbe; ++i) {
					auto& entry = table[(home + i) & (kBuckets - 1)];
					if (entry.object.get() == value) {
						entry.frame = frame;
						if (lean)
							hint = (home + i) % kBuckets + 1;
						return entry.id;
					}
					if (!entry.object && !open)
						open = &entry;
				}
				if (!open || next == UINT64_MAX)
					return 0;
				open->object.copy_from(value);
				open->id = ++next;
				open->frame = frame;
				if (lean)
					hint = static_cast<std::size_t>(open - table.data()) + 1;
				return open->id;
			}

			[[nodiscard]] Serial Find(const IUnknown* value) const noexcept
			{
				if (!value)
					return 0;
				const auto home = Home(value);
				for (std::size_t i = 0; i < kMaxProbe; ++i) {
					const auto& entry = table[(home + i) & (kBuckets - 1)];
					if (entry.object.get() == value)
						return entry.id;
				}
				return 0;
			}
		};

		struct Owner
		{
			explicit Owner(DWORD a_tid) : tid(a_tid) {}
			Exchange queue;
			Pins pins;
			Exchange::WriteLease writer;
			Exchange::ReadLease reader;
			Native pending;
			const Native* dispatch{};
			const PreparedRow* pendingChild{};
			std::unique_ptr<Child::Schedule> child;
			std::unique_ptr<SceneCapture> sceneIndex;
			bool childLost{}, lean{};
			Child::LeanCounts leanCounts;
			std::array<ID3D11ClassInstance*, D3D11_SHADER_MAX_INTERFACES> classScratch{};

			[[nodiscard]] Child::LeanCounts* Lean() noexcept { return lean ? &leanCounts : nullptr; }
			RigidRow candidate;
			SceneGeneration stamp;
			Context* context{};
			RE::NiCamera* camera{};
			RE::BSShaderAccumulator* accumulator{};
			const DWORD tid;
			Word ordinal{}, draws{}, remaining{ kMaxWorlds }, setupLimit{ kSetupLimit };
			bool setup{}, setupInterrupted{}, accepted{}, pendingEarly{}, capped{}, materialProbe{};
			bool allowAlternateWorldFlags{};
		};

		constinit std::atomic<Owner*> coordinator{};
		constinit std::atomic<DWORD> assignedTid{};
		constinit std::atomic<const char*> status{ "unrequested" };
		thread_local Owner* world{};
		WorldFn originalWorld{};
		SetupFn originalSetup{};
		DrawFn originalDraw{};
		BatchFn originalBatch{};
		std::array<std::uintptr_t, 2> childRelays{}, childThunks{};
		constinit std::atomic<const char*> childState{ "off" };

		bool Capturing(const Owner& owner) noexcept
		{
			if (owner.sceneIndex)
				return static_cast<bool>(owner.sceneIndex->writer);
			return owner.child ? owner.child->Active() : static_cast<bool>(owner.writer);
		}
		FrameStampFn frameStamp{};
		ResolveSourceFn resolveSource{};
		std::uintptr_t image{}, shapeVtable{}, propertyVtable{}, materialVtable{}, shaderVtable{};
		bool alternateWorldFlagsVerified{};
		std::array<std::uintptr_t, 3> continuations{};
		std::array<std::uintptr_t, 3> thunkAddresses{};

		namespace Code
		{
			constexpr auto setupAndDispatch = REL::make_pattern<
				"44 8B CD 49 8B D6 48 8B CF E8 51 16 00 00 48 8B CF E8 29 E8 FF FF 49 8B 06">();
			constexpr auto worldCall = REL::make_pattern<"48 8B 88 28 01 00 00 E8 99 D6 FD FF">();

			bool Bodies() noexcept
			{
				return REL::verify_code(image + kWorld, REL::make_pattern<"48 85 C9 74 7C 48 89 5C 24 08 48 89">()) &&
					REL::verify_code(image + 0x12C1649, REL::make_pattern<"48 89 1D 18 F8 F0 01 E8 5B 50 FD FF">()) &&
					REL::verify_code(image + 0x12966B0, REL::make_pattern<"48 89 0D 69 A7 F3 01 C3">()) &&
					REL::verify_code(image + kSetup, REL::make_pattern<"48 89 5C 24 08 48 89 6C 24 10 48 89">()) &&
					REL::verify_code(image + kDraw, REL::make_pattern<"4C 8B DC 41 56 48 83 EC 70 4C 8B 71">()) &&
					REL::verify_code(image + kIndexedCall, REL::make_pattern<"FF 50 60 48 8B 5C 24">());
			}

			bool ChildRelays(bool hooked) noexcept
			{
				for (std::size_t i = 0; i < kChildCalls.size(); ++i) {
					const auto target = hooked ? childRelays[i] : image + kRenderBatches;
					if (!target || !Util::VersionedRelocation::IsCallTo(image + kChildCalls[i], target))
						return false;
					if (!hooked)
						continue;
					if (!REL::verify_code(target, REL::make_pattern<"FF 25 00 00 00 00">()))
						return false;
					std::uintptr_t thunk{};
					std::memcpy(&thunk, reinterpret_cast<const void*>(target + 6), sizeof(thunk));
					if (thunk != childThunks[i])
						return false;
				}
				return true;
			}

			bool ChildInstalled(bool hooked) noexcept
			{
				return REL::verify_code(image + 0x12CADBF, REL::make_pattern<
					       "48 8B 83 30 01 00 00 48 8B 88 B0 00 00 00 48 85 C9 74 2D F6 41 26 01 76 09 8B D7 E8 61 B4 03 00 EB 1E 44 8B CF C7 44 24 20 08 00 00 00 BA 01 00 00 00 41 B8 74 60 00 5C 48 8B CB">()) &&
				       REL::verify_code(image + 0x12CADFF, REL::make_pattern<
					       "48 8B 83 30 01 00 00 48 8B 48 78 48 85 C9 74 2D F6 41 26 01 76 09 8B D7 E8 24 B4 03 00 EB 1E 44 8B CF C7 44 24 20 01 00 00 00 BA 01 00 00 00 41 B8 74 60 00 5C 48 8B CB">()) &&
				       REL::verify_code(image + kRenderBatches, REL::make_pattern<
					       "48 89 5C 24 10 48 89 6C 24 18 56 57 41 54 41 56 41 57 48 83 EC 30 45 8B F9 41 8B E8 44 8B E2 48 8B D9 E8 49 98 FC FF 48 63 84 24 80 00 00 00">()) &&
				       REL::verify_code(image + kBucketCall, REL::make_pattern<"E8 E1 B0 03 00 88 83 40 01 00">()) &&
				       ChildRelays(hooked);
			}

			bool Installed() noexcept
			{
				constexpr std::array calls{ kWorldCall, kSetupCall, kDrawCall };
				for (std::size_t i = 0; i < calls.size(); ++i) {
					const auto relay = continuations[i];
					if (!relay || !Util::VersionedRelocation::IsCallTo(image + calls[i], relay) ||
						!REL::verify_code(relay, REL::make_pattern<"FF 25 00 00 00 00">()))
						return false;
					std::uintptr_t target{};
					std::memcpy(&target, reinterpret_cast<const void*>(relay + 6), sizeof(target));
					if (target != thunkAddresses[i])
						return false;
				}
				return Bodies();
			}
		}

		bool HasVtable(const void* ptr, std::uintptr_t expected) noexcept
		{
			return ptr && *static_cast<const std::uintptr_t*>(ptr) == expected;
		}

		NativeRoots ReadRoots(RE::BSRenderPass* pass, RE::BSShader* shader, Word flags) noexcept
		{
			if (!pass || pass->shader != shader || !globals::deferred->deferredPass ||
				world->camera != *reinterpret_cast<RE::NiCamera* const*>(image + kCurrentCamera) ||
				world->accumulator != *reinterpret_cast<RE::BSShaderAccumulator* const*>(image + kCurrentAccumulator) ||
				!HasVtable(shader, shaderVtable) || !HasVtable(pass->geometry, shapeVtable) ||
				!HasVtable(pass->shaderProperty, propertyVtable))
				return {};
			const auto raw = static_cast<RE::BSLightingShader*>(shader)->currentRawTechnique;
			if (raw & kUnsupportedRaw || !(flags & 1u) || !(flags & 0x40u) || (flags & ~0x51u))
				return {};
			const auto* shape = static_cast<const RE::BSTriShape*>(pass->geometry);
			const auto& geo = shape->GetGeometryRuntimeData();
			const auto* material = pass->shaderProperty->material;
			if (geo.alphaProperty || geo.skinInstance || geo.shaderProperty.get() != pass->shaderProperty ||
				!geo.rendererData || !HasVtable(material, materialVtable))
				return {};
			const auto* m = static_cast<const RE::BSLightingShaderMaterial*>(material);
			const auto desc = std::bit_cast<Serial>(geo.rendererData->vertexDesc);
			const auto stride = static_cast<Word>(desc & 15u) * 4u;
			const auto count = static_cast<Word>(shape->GetTrishapeRuntimeData().triangleCount) * 3u;
			if (stride == 0 || count == 0 || desc != std::bit_cast<Serial>(geo.vertexDesc) ||
				m->diffuseRenderTargetSourceIndex != -1 || std::bit_cast<Word>(m->materialAlpha) != 0x3f800000u ||
				(std::bit_cast<Word>(m->refractionPower) & 0x7fffffffu))
				return {};

			return { pass, pass->geometry, geo.rendererData, material, REX::W32::AsReal(geo.rendererData->vertexBuffer),
				REX::W32::AsReal(geo.rendererData->indexBuffer), desc, stride, count, raw };
		}

		Material SourceMaterial(const NativeRoots& roots, bool alpha, Word flags) noexcept
		{
			const auto* pass = roots.pass;
			const auto* m = static_cast<const RE::BSLightingShaderMaterial*>(roots.material);
			const auto bits = [](float value) { return std::bit_cast<Word>(value); };
			return {
				.scalarBits = { bits(m->texCoordOffset[0].x), bits(m->texCoordOffset[0].y),
					bits(m->texCoordOffset[1].x), bits(m->texCoordOffset[1].y), bits(m->texCoordScale[0].x),
					bits(m->texCoordScale[0].y), bits(m->texCoordScale[1].x), bits(m->texCoordScale[1].y),
					bits(m->specularColor.red), bits(m->specularColor.green), bits(m->specularColor.blue),
					bits(m->materialAlpha), bits(m->refractionPower), bits(m->specularPower),
					bits(m->specularColorScale), bits(m->subSurfaceLightRolloff), bits(m->rimLightPower),
					static_cast<Word>(m->textureClampMode) },
				.technique = pass->passEnum, .rawTechnique = roots.raw, .renderFlags = flags,
				.lightCounts = static_cast<Word>(pass->numLights) | (static_cast<Word>(pass->numShadowLights) << 8),
				.alphaTestRequest = alpha
			};
		}

		Native ReadNative(RE::BSRenderPass* pass, RE::BSShader* shader, bool alpha, Word flags, Word ordinal) noexcept
		{
			const auto roots = ReadRoots(pass, shader, flags);
			if (!roots.pass)
				return {};
			const auto* shape = static_cast<const RE::BSTriShape*>(roots.shape);
			Native out{};
			static_cast<NativeRoots&>(out) = roots;
			out.ordinal = ordinal;
			std::memcpy(out.pose.current.data(), &shape->world, sizeof(Transform));
			std::memcpy(out.pose.origin.data(), reinterpret_cast<const void*>(image + kOrigin), sizeof(Translation));
			if (!world->sceneIndex) {
				std::memcpy(out.pose.previous.data(), &shape->previousWorld, sizeof(Transform));
				std::memcpy(out.pose.previousOrigin.data(), reinterpret_cast<const void*>(image + kPreviousOrigin), sizeof(Translation));
			}
			out.pose.mxcsr = _mm_getcsr() & ~0x3fu;
			out.pose.useCurrentForPrevious = (flags & 0x10u) != 0;
			out.scalar = SourceMaterial(roots, alpha, flags);
			return out;
		}

		bool CheckNative(Owner& owner, const Native& expected, RE::BSRenderPass* pass, RE::BSShader* shader) noexcept
		{
			const auto flags = expected.scalar.renderFlags;
			const auto alpha = expected.scalar.alphaTestRequest;
			auto* const lean = owner.Lean();
			if (!lean)
				return expected == ReadNative(pass, shader, alpha, flags, expected.ordinal);
			const auto roots = ReadRoots(pass, shader, flags);
			if (!roots.pass)
				return false;
			++lean->nativePayloadCopies;
			if (roots != static_cast<const NativeRoots&>(expected))
				return false;
			const auto* shape = static_cast<const RE::BSTriShape*>(roots.shape);
			return Child::SamePoseInPlace(expected.pose, &shape->world, &shape->previousWorld,
				reinterpret_cast<const void*>(image + kOrigin), reinterpret_cast<const void*>(image + kPreviousOrigin),
				_mm_getcsr() & ~0x3fu, (flags & 0x10u) != 0) &&
				expected.scalar.SameSource(SourceMaterial(roots, alpha, flags));
		}

		void SetupThunk(RE::BSRenderPass* pass, RE::BSShader* shader, bool alpha, Word flags)
		{
			auto* const owner = world;
			if (!owner || !Capturing(*owner) || owner->capped)
				return originalSetup(pass, shader, alpha, flags);
			if (owner->setup || owner->dispatch) {
				owner->setupInterrupted = true;
				owner->accepted = false;
				owner->pending = {};
				owner->pendingChild = nullptr;
				return originalSetup(pass, shader, alpha, flags);
			}
			owner->pending = {};
			owner->pendingEarly = false;
			owner->pendingChild = nullptr;
			const bool full = owner->sceneIndex ? owner->sceneIndex->writer.InputData().count == SceneIndex::kRows :
			                  owner->child ? owner->child->Full() : owner->writer.InputData().count == kMaxRows;
			if (owner->ordinal == owner->setupLimit || full) {
				if (owner->sceneIndex)
					(full ? scenes.rowCapped : scenes.setupCapped).fetch_add(1, std::memory_order_relaxed);
				if (owner->child)
					owner->child->Overflow();
				owner->capped = true;
				counts.limited.fetch_add(1, std::memory_order_relaxed);
				return originalSetup(pass, shader, alpha, flags);
			}
			const auto ordinal = ++owner->ordinal;
			const auto before = ReadNative(pass, shader, alpha, flags, ordinal);
			const auto* childEarlier = before.pass && owner->child ? owner->child->Before({
				owner->pins.Find(before.vb), owner->pins.Find(before.ib), before.vertexDesc,
				before.scalar.technique, before.scalar.rawTechnique, before.scalar.renderFlags },
				before.pose, before.scalar, before.stride, before.expectedIndices) : nullptr;
			const auto* earlier = before.pass && owner->reader ? owner->reader.OutputData().Find(owner->stamp, ordinal) : nullptr;
			const bool early = earlier && earlier->candidate.pose == before.pose &&
				earlier->candidate.material.SameSource(before.scalar) && earlier->candidate.mesh.vertexDesc == before.vertexDesc &&
				earlier->candidate.mesh.vb == owner->pins.Find(before.vb) && earlier->candidate.mesh.ib == owner->pins.Find(before.ib);
			if (early)
				counts.early.fetch_add(1, std::memory_order_relaxed);
			owner->setupInterrupted = false;
			owner->setup = true;
			originalSetup(pass, shader, alpha, flags);
			owner->setup = false;
			if (Capturing(*owner) && !owner->setupInterrupted && before.pass &&
				CheckNative(*owner, before, pass, shader)) {
				owner->pending = before;
				owner->pendingEarly = early;
				owner->pendingChild = childEarlier;
				counts.setups.fetch_add(1, std::memory_order_relaxed);
			} else {
				counts.unsupported.fetch_add(1, std::memory_order_relaxed);
			}
		}

		void DrawThunk(RE::BSRenderPass* pass)
		{
			auto* const owner = world;
			if (!owner || !Capturing(*owner))
				return originalDraw(pass);
			if (owner->dispatch) {
				++owner->draws;
				owner->accepted = false;
				return originalDraw(pass);
			}
			const auto witness = std::exchange(owner->pending, {});
			const bool early = std::exchange(owner->pendingEarly, false);
			const auto* childEarlier = std::exchange(owner->pendingChild, nullptr);
			if (!witness.pass || witness.pass != pass)
				return originalDraw(pass);

			owner->dispatch = &witness;
			owner->draws = 0;
			owner->accepted = false;
			originalDraw(pass);
			owner->dispatch = nullptr;
			if (!Capturing(*owner) || !owner->accepted || owner->draws != 1)
				return;
			if (owner->sceneIndex) {
				auto& capture = *owner->sceneIndex;
				if (capture.writer.InputData().Append(capture.candidate)) {
					scenes.observations.fetch_add(1, std::memory_order_relaxed);
					if (witness.ordinal > kSetupLimit)
						scenes.tailObservations.fetch_add(1, std::memory_order_relaxed);
				}
				return;
			}
			const auto& candidate = owner->candidate;
			if (owner->child) {
				owner->child->Record(candidate, childEarlier, owner->Lean());
				return;
			}
			if (!owner->writer.InputData().Append(candidate))
				return;
			counts.observed.fetch_add(1, std::memory_order_relaxed);
			if (owner->reader && owner->reader.OutputData().Match(owner->stamp, candidate)) {
				counts.exact.fetch_add(1, std::memory_order_relaxed);
				if (early)
					counts.earlyConfirmed.fetch_add(1, std::memory_order_relaxed);
			}
			if (candidate.mesh.resident.source)
				counts.resident.fetch_add(1, std::memory_order_relaxed);
		}

		bool Ready(Owner& owner, Context* ctx, SceneGeneration stamp) noexcept
		{
			if (!ValidStamp(stamp) || stamp.frame > Exchange::kMaxFrame || !ctx ||
				(ctx != owner.context && ctx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE))
				return false;
			if (stamp.frame <= owner.stamp.frame) {
				if (owner.child)
					owner.child->InvalidateWorld();
				owner.queue.CancelBefore(owner.stamp.frame + 1);
				return false;
			}
			if (owner.sceneIndex) {
				auto& capture = *owner.sceneIndex;
				const auto epoch = Sources::CpuSourceEpoch();
				if (!epoch) {
					scenes.missingSource.fetch_add(1, std::memory_order_relaxed);
					return false;
				}
				const Serial context = capture.generation.context + (owner.context != ctx);
				const SceneIndex::Generation next{ stamp.scene, stamp.device, epoch, context };
				if (capture.generation != next)
					capture.exchange.CancelBefore(stamp.frame);
				capture.generation = next;
				owner.stamp = stamp;
				owner.context = ctx;
				owner.ordinal = 0;
				owner.capped = false;
				if (auto reader = capture.exchange.TryAcquire(stamp.frame - 1); reader) {
					if (reader.OutputData().generation == next)
						scenes.Record(reader.OutputData());
				}
				capture.writer = capture.exchange.BeginWrite(stamp.frame);
				if (!capture.writer) {
					scenes.noSlot.fetch_add(1, std::memory_order_relaxed);
					return false;
				}
				capture.writer.InputData().Begin(next, stamp.frame);
				scenes.worlds.fetch_add(1, std::memory_order_relaxed);
				return true;
			}
			const bool reset = stamp.scene != owner.stamp.scene || stamp.device != owner.stamp.device ||
				stamp.arena != owner.stamp.arena || ctx != owner.context || stamp.frame != owner.stamp.frame + 1;
			if (reset)
				owner.queue.CancelBefore(stamp.frame);
			owner.pins.Age(stamp.frame, reset);
			owner.stamp = stamp;
			owner.context = ctx;
			owner.ordinal = 0;
			owner.capped = false;
			if (owner.child) {
				owner.child->BeginWorld(stamp, reset);
				return true;
			}
			owner.reader = owner.queue.TryAcquire(stamp.frame - 1);
			if (owner.reader) {
				counts.planHits.fetch_add(1, std::memory_order_relaxed);
				counts.packed.fetch_add(owner.reader.OutputData().count, std::memory_order_relaxed);
			} else {
				counts.planMisses.fetch_add(1, std::memory_order_relaxed);
			}
			owner.writer = owner.queue.BeginWrite(stamp.frame);
			if (!owner.writer) {
				counts.noSlot.fetch_add(1, std::memory_order_relaxed);
				owner.reader.Reset();
				return false;
			}
			owner.writer.InputData().Begin(stamp);
			return true;
		}

		template <Word Lane>
		void ChildThunk(RE::BSShaderAccumulator* acc, Word clear, Word passRange, Word flags, std::int32_t bucket)
		{
			auto* const owner = world;
			constexpr std::int32_t expected = Lane == 0 ? 8 : 1;
			if (!owner || !owner->child || owner->accumulator != acc || bucket != expected || clear != 1 ||
				passRange != 0x5C006074 || !globals::deferred->deferredPass)
				return originalBatch(acc, clear, passRange, flags, bucket);
			if (owner->setup || owner->dispatch) {
				owner->child->InvalidateWorld();
				owner->setupInterrupted = true;
				owner->accepted = false;
				return originalBatch(acc, clear, passRange, flags, bucket);
			}
			if (!owner->child->Begin(Lane))
				return originalBatch(acc, clear, passRange, flags, bucket);
			owner->ordinal = 0;
			owner->capped = false;
			owner->pending = {};
			owner->pendingChild = nullptr;
			bool complete = false;
			const auto close = SKSE::stl::scope_exit([owner, &complete]() noexcept {
				owner->pending = {};
				owner->pendingChild = nullptr;
				if (complete)
					owner->child->End();
				else
					owner->child->InvalidateWorld();
			});
			originalBatch(acc, clear, passRange, flags, bucket);
			complete = true;
		}

		void WorldThunk(RE::NiCamera* camera, RE::BSShaderAccumulator* acc, Word flags)
		{
			if (GetCurrentThreadId() != assignedTid.load(std::memory_order_acquire))
				return originalWorld(camera, acc, flags);
			auto* const owner = coordinator.load(std::memory_order_acquire);
			if (!owner || !owner->remaining)
				return originalWorld(camera, acc, flags);
			if (world) {
				world->pending = {};
				world->pendingChild = nullptr;
				world->setupInterrupted = true;
				if (world->child)
					world->child->InvalidateWorld();
				world->writer.Cancel();
				if (world->sceneIndex)
					world->sceneIndex->writer.Cancel();
				world->accepted = false;
				if (world->materialProbe)
					MaterialProbe::EndWorld();
				return originalWorld(camera, acc, flags);
			}
			const bool flagsSupported = flags == kWorldFlags ||
				(owner->allowAlternateWorldFlags && flags == (kWorldFlags | kWorldPreviousUsesCurrent));
			if (!camera || !acc || !flagsSupported || !globals::state->inWorld ||
				acc->GetRuntimeData().renderMode != RE::BSShaderAccumulator::RENDER_MODE::kNormal ||
				!Code::Installed() || !Ready(*owner, globals::d3d::context, frameStamp()))
				return originalWorld(camera, acc, flags);
			if (owner->child && (owner->childLost || !Code::ChildInstalled(true))) {
				owner->child->InvalidateWorld();
				owner->childLost = true;
				childState.store("owner-lost");
				return originalWorld(camera, acc, flags);
			}
			owner->leanCounts = {};
			counts.worlds.fetch_add(1, std::memory_order_relaxed);
			--owner->remaining;
			owner->camera = camera;
			owner->accumulator = acc;
			world = owner;
			if (owner->materialProbe)
				MaterialProbe::BeginWorld(owner->stamp.frame, owner->stamp.scene, owner->stamp.device, owner->context, image);
			const auto close = SKSE::stl::scope_exit([owner]() noexcept {
				if (owner->materialProbe)
					MaterialProbe::EndWorld();
				if (owner->lean)
					Child::RecordLean(owner->leanCounts);
				world = nullptr;
				owner->camera = nullptr;
				owner->accumulator = nullptr;
				owner->pending = {};
				owner->pendingChild = nullptr;
				if (owner->sceneIndex) {
					scenes.scanned.fetch_add(owner->ordinal, std::memory_order_relaxed);
					auto& writer = owner->sceneIndex->writer;
					if (writer && writer.Commit())
						scenes.sealed.fetch_add(1, std::memory_order_relaxed);
					writer.Cancel();
				}
				if (owner->remaining && owner->writer && owner->writer.InputData().count && owner->writer.Commit())
					counts.published.fetch_add(1, std::memory_order_relaxed);
				owner->writer.Cancel();
				owner->reader.Reset();
				if (!owner->remaining) {
					owner->queue.CancelBefore(owner->stamp.frame + 1);
					if (owner->child)
						owner->child->InvalidateWorld();
					owner->pins.Age(owner->stamp.frame, true);
					status.store("budget");
				}
			});
			return originalWorld(camera, acc, flags);
		}
	}

	bool Requested() noexcept
	{
		static const bool requested = []() noexcept {
			try {
				std::error_code ec;
				return std::filesystem::exists(kMarker, ec) && !ec;
			} catch (...) {
				return false;
			}
		}();
		return requested;
	}

	bool ChildRequested() noexcept
	{
		static const bool requested = []() noexcept {
			try {
				std::error_code ec;
				return std::filesystem::exists(kChildMarker, ec) && !ec;
			} catch (...) {
				return false;
			}
		}();
		return requested;
	}

	std::size_t Reserve() noexcept
	{
		return Requested() && REL::Module::get().version() == SKSE::RUNTIME_SSE_1_5_97 ?
			kTrampoline + (ChildRequested() && !SceneRequested() ? kChildTrampoline : 0) : 0;
	}

	bool Install(FrameStampFn stamp, ResolveSourceFn source) noexcept try
	{
		if (!Requested())
			return false;
		if (frameStamp)
			return Code::Installed();
		if (SceneRequested() && !Sources::Requested()) {
			status.store("scene-index-source-marker");
			return false;
		}
		if (!stamp || REL::Module::get().version() != SKSE::RUNTIME_SSE_1_5_97) {
			status.store("runtime-or-stamp");
			return false;
		}
		std::error_code ec;
		if (std::filesystem::exists(kOtherOwner, ec) || ec || std::filesystem::exists(kOrdinarySetup, ec) || ec) {
			status.store("utility-owners-conflict");
			return false;
		}
		image = REL::Module::get().base();
		if (!Code::Bodies() || !REL::verify_code(image + kWorldCall - 7, Code::worldCall) ||
			!REL::verify_code(image + kSetupCall - 9, Code::setupAndDispatch)) {
			status.store("native-owner");
			return false;
		}
		auto& trampoline = SKSE::GetTrampoline();
		if (trampoline.free_size() < kTrampoline) {
			status.store("trampoline-full");
			return false;
		}

		// The native world call ORs its previous-transform selector into the main flags.
		alternateWorldFlagsVerified = (SceneRequested() || MaterialProbe::ObserveRequested()) &&
			REL::verify_code(image + kWorldCall - 23, REL::make_pattern<
				"F6 DB 45 1B C0 41 83 E0 10 41 83 C8 41 49 8B D6 48 8B 88 28 01 00 00">());
		shapeVtable = REL::Relocation<std::uintptr_t>{ RE::VTABLE_BSTriShape[0] }.address();
		propertyVtable = REL::Relocation<std::uintptr_t>{ RE::VTABLE_BSLightingShaderProperty[0] }.address();
		materialVtable = REL::Relocation<std::uintptr_t>{ RE::VTABLE_BSLightingShaderMaterial[0] }.address();
		shaderVtable = REL::Relocation<std::uintptr_t>{ RE::VTABLE_BSLightingShader[0] }.address();
		originalWorld = reinterpret_cast<WorldFn>(image + kWorld);
		originalSetup = reinterpret_cast<SetupFn>(image + kSetup);
		originalDraw = reinterpret_cast<DrawFn>(image + kDraw);
		frameStamp = stamp;
		resolveSource = source;
		(void)trampoline.write_call<5>(image + kSetupCall, SetupThunk);
		(void)trampoline.write_call<5>(image + kDrawCall, DrawThunk);
		(void)trampoline.write_call<5>(image + kWorldCall, WorldThunk);
		thunkAddresses = { reinterpret_cast<std::uintptr_t>(&WorldThunk),
			reinterpret_cast<std::uintptr_t>(&SetupThunk), reinterpret_cast<std::uintptr_t>(&DrawThunk) };
		continuations = { Util::VersionedRelocation::GetCallTarget(image + kWorldCall),
			Util::VersionedRelocation::GetCallTarget(image + kSetupCall), Util::VersionedRelocation::GetCallTarget(image + kDrawCall) };
		if (ChildRequested() && !SceneRequested()) {
			if (trampoline.free_size() < kChildTrampoline) {
				childState.store("trampoline-full");
			} else if (!Code::ChildInstalled(false)) {
				childState.store("native-owner");
			} else {
				originalBatch = reinterpret_cast<BatchFn>(image + kRenderBatches);
				constexpr std::array<BatchFn, 2> thunks{ ChildThunk<0>, ChildThunk<1> };
				for (std::size_t i = 0; i < thunks.size(); ++i) {
					(void)trampoline.write_call<5>(image + kChildCalls[i], thunks[i]);
					childRelays[i] = Util::VersionedRelocation::GetCallTarget(image + kChildCalls[i]);
					childThunks[i] = reinterpret_cast<std::uintptr_t>(thunks[i]);
				}
				childState.store(Code::ChildInstalled(true) ? "installed" : "native-owner");
			}
		}
		status.store(Code::Installed() ? "installed" : "native-owner");
		return Code::Installed();
	} catch (...) {
		status.store("installation-failed");
		return false;
	}

	bool Start() noexcept
	{
		if (!frameStamp || !Code::Installed() || !Lifecycle::ClaimOwner())
			return false;
		if (const auto* existing = coordinator.load(std::memory_order_acquire))
			return existing->tid == GetCurrentThreadId();
		try {
			auto owner = std::make_unique<Owner>(GetCurrentThreadId());
			if (SceneRequested()) {
				// Widen only the scene observation budget. Row storage, source identity,
				// the ordinary material probe and the number of captured worlds stay fixed.
				std::error_code ec;
				if (std::filesystem::is_regular_file(kWideSceneMarker, ec) && !ec)
					owner->setupLimit = kWideSceneLimit;
				scenes.setupLimit.store(owner->setupLimit, std::memory_order_relaxed);
				auto capture = std::make_unique<SceneCapture>();
				if (!capture->exchange.Start()) {
					status.store("scene-index-worker-start");
					return false;
				}
				owner->sceneIndex = std::move(capture);
			}
			owner->materialProbe = !owner->sceneIndex && MaterialProbe::Requested();
			owner->allowAlternateWorldFlags = alternateWorldFlagsVerified &&
				(owner->sceneIndex || (owner->materialProbe && MaterialProbe::ObserveRequested()));
			if (originalBatch && Code::ChildInstalled(true)) {
				auto schedule = std::make_unique<Child::Schedule>();
				if (schedule->Start()) {
					owner->child = std::move(schedule);
					std::error_code ec;
					owner->lean = std::filesystem::exists(kLeanMarker, ec) && !ec;
					childState.store(owner->lean ? "staging-lean" : "staging");
				} else {
					childState.store("worker-start");
				}
			}
			if (!owner->sceneIndex && !owner->child && !owner->queue.Start()) {
				status.store("worker-start");
				return false;
			}
			assignedTid.store(owner->tid, std::memory_order_release);
			coordinator.store(owner.release(), std::memory_order_release);
			status.store("running");
			return true;
		} catch (...) {
			status.store("allocation");
			return false;
		}
	}

	void Stop() noexcept
	{
		if (GetCurrentThreadId() != assignedTid.load(std::memory_order_acquire))
			return;
		auto* const owner = coordinator.load(std::memory_order_acquire);
		if (!owner || world)
			return;
		coordinator.store(nullptr, std::memory_order_release);
		assignedTid.store(0, std::memory_order_release);
		if (owner->child) {
			owner->child->Stop();
			childState.store("stopped");
		}
		if (owner->sceneIndex)
			owner->sceneIndex->exchange.Stop();
		owner->queue.Stop();
		if (owner->materialProbe)
			MaterialProbe::Reset();
		delete owner;
		status.store("stopped");
	}

	Status GetStatus() noexcept
	{
		return { status.load(), counts.worlds.load(), counts.published.load(), counts.noSlot.load(),
			counts.planHits.load(), counts.planMisses.load(), counts.setups.load(), counts.indexed.load(),
			counts.observed.load(), counts.exact.load(), counts.early.load(), counts.earlyConfirmed.load(),
			counts.packed.load(), counts.resident.load(), counts.unsupported.load(), counts.limited.load() };
	}

	SceneIndex::Status SceneIndex::ReadStatus() noexcept
	{
		return { scenes.worlds.load(), scenes.observations.load(), scenes.sealed.load(), scenes.ready.load(),
			scenes.missingSource.load(), scenes.noSlot.load(), scenes.added.load(), scenes.materialChanges.load(),
			scenes.basisHits.load(), scenes.retired.load(), scenes.ambiguous.load(), scenes.rejected.load(),
			scenes.saturated.load(), scenes.resets.load(), scenes.setupLimit.load(), scenes.scanned.load(),
			scenes.setupCapped.load(), scenes.rowCapped.load(), scenes.tailObservations.load() };
	}

	Child::Status Child::ReadStatus() noexcept
	{
		return { childState.load(), { Child::counts[0].Read(), Child::counts[1].Read() } };
	}

	void ObserveIndexed(Context* ctx, const void* returnPC, Word count, Word first, std::int32_t base) noexcept
	{
		auto* const owner = world;
		if (!owner || !Capturing(*owner) || !owner->dispatch)
			return;
		if (++owner->draws != 1 || ctx != owner->context ||
			reinterpret_cast<std::uintptr_t>(returnPC) != image + kIndexedReturn)
			return;
		counts.indexed.fetch_add(1, std::memory_order_relaxed);
		const auto& native = *owner->dispatch;
		if (count != native.expectedIndices || first || base || !native.vb || !native.ib ||
			!CheckNative(*owner, native, native.pass, native.pass->shader))
			return;
		const auto mxcsr = _mm_getcsr();
		const auto restoreControl = SKSE::stl::scope_exit([mxcsr]() noexcept { _mm_setcsr(mxcsr); });

		winrt::com_ptr<ID3D11Buffer> vb, ib;
		winrt::com_ptr<ID3D11InputLayout> layout;
		winrt::com_ptr<ID3D11VertexShader> vs;
		winrt::com_ptr<ID3D11PixelShader> ps;
		UINT stride{}, vertexOffset{}, indexOffset{};
		DXGI_FORMAT format{};
		ctx->IAGetVertexBuffers(0, 1, vb.put(), &stride, &vertexOffset);
		ctx->IAGetIndexBuffer(ib.put(), &format, &indexOffset);
		if (vb.get() != native.vb || ib.get() != native.ib || stride != native.stride || vertexOffset || indexOffset ||
			format != DXGI_FORMAT_R16_UINT)
			return;
		if (owner->sceneIndex) {
			auto& capture = *owner->sceneIndex;
			const auto source = Sources::IdentifyCpuDraw({ native.source, vb.get(), ib.get(), native.vertexDesc,
				stride, count, first, base, vertexOffset, indexOffset, static_cast<Word>(format) });
			if (!source || source.deviceEpoch != capture.generation.sources) {
				scenes.missingSource.fetch_add(1, std::memory_order_relaxed);
				return;
			}
			const auto& material = native.scalar;
			capture.candidate = { { source, native.pose.current, material.technique, material.rawTechnique, material.renderFlags },
				{ material.scalarBits, material.alphaTestRequest }, native.pose.origin, native.pose.mxcsr, native.ordinal };
			owner->accepted = true;
			return;
		}
		ctx->IAGetInputLayout(layout.put());
		auto* const lean = owner->Lean();
		const auto ordinary = [owner, lean](auto&& query) {
			if (lean)
				return Child::OrdinaryClasses(owner->classScratch, query, lean);
			std::array<ID3D11ClassInstance*, D3D11_SHADER_MAX_INTERFACES> classes{};
			return Child::OrdinaryClasses(classes, query, nullptr);
		};
		if (!layout || !ordinary([&](auto** values, UINT* size) { ctx->VSGetShader(vs.put(), values, size); }) ||
			!ordinary([&](auto** values, UINT* size) { ctx->PSGetShader(ps.put(), values, size); }) || !vs || !ps)
			return;

		auto& row = owner->candidate;
		row = { .pose = native.pose, .material = native.scalar, .ordinal = native.ordinal };
		const auto token = [owner, lean](IUnknown* ptr, Pins::Slot slot) { return owner->pins.Token(ptr, owner->stamp.frame, slot, lean); };
		row.mesh.vb = token(vb.get(), Pins::Vertex);
		row.mesh.ib = token(ib.get(), Pins::Index);
		row.mesh.layout = token(layout.get(), Pins::Layout);
		row.mesh.vertexDesc = native.vertexDesc;
		row.mesh.stride = stride;
		row.mesh.indexCount = count;
		row.mesh.firstIndex = first;
		row.material.vs = token(vs.get(), Pins::VS);
		row.material.ps = token(ps.get(), Pins::PS);
		if (!row.Valid())
			return;

		std::array<ID3D11ShaderResourceView*, 4> views{};
		std::array<ID3D11SamplerState*, 4> samplers{};
		ctx->PSGetShaderResources(0, static_cast<UINT>(views.size()), views.data());
		ctx->PSGetSamplers(0, static_cast<UINT>(samplers.size()), samplers.data());
		bool pinned = true;
		for (std::size_t i = 0; i < views.size(); ++i) {
			row.material.textures[i] = token(views[i], static_cast<Pins::Slot>(Pins::Texture0 + i));
			row.material.samplers[i] = token(samplers[i], static_cast<Pins::Slot>(Pins::Sampler0 + i));
			if (views[i]) {
				pinned &= row.material.textures[i] != 0;
			}
			if (samplers[i]) {
				pinned &= row.material.samplers[i] != 0;
			}
		}
		if (pinned && owner->materialProbe && !native.scalar.alphaTestRequest) {
			MaterialProbe::Observe({ vs.get(), ps.get(), views[0], views[1], row.material.vs, row.material.ps,
				row.material.technique, row.material.rawTechnique, native.pass->shader });
		}
		for (auto* view : views)
			if (view)
				view->Release();
		for (auto* sampler : samplers)
			if (sampler)
				sampler->Release();
		if (!pinned)
			return;
		if (resolveSource && owner->stamp.arena) {
			const auto resident = resolveSource({ native.source, vb.get(), ib.get(), native.vertexDesc,
				stride, count, first, base, vertexOffset, indexOffset, static_cast<Word>(format) });
			if (resident && resident.source && resident.arena == owner->stamp.arena &&
				resident.source.deviceEpoch == owner->stamp.device && resident.bound.count == count)
				row.mesh.resident = { resident.source, resident.arena, resident.version, resident.positionBase, resident.vertexCount };
		}
		owner->accepted = true;
	}
}
