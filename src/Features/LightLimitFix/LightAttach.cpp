#include "Features/LightLimitFix/LightAttach.h"

#include "Features/LightLimitFix.h"
#include "Features/LightLimitFix/LightAttachGate.h"
#include "Globals.h"
#include "LightAttachSurvey.h"
#include "State.h"
#include "Utils/VersionedRelocation.h"

#include <RE/B/BSPortal.h>

#include <atomic>
#include <bit>
#include <chrono>
#include <cstring>
#include <mutex>

namespace LightAttach
{
	namespace
	{
		// The per-frame dynamic light call: inlined in ShadowSceneNode::ProcessQueuedLights on AE (same offset on 1.6 and 1.7).
		constexpr std::uintptr_t kDynamicEnableCallOffset = 0x6E2;
		// On SE 1.5.97 and VR 1.4.15 the same call sits in ShadowSceneNode::PurgeStaleLights, which the address library does not cover on VR.
		constexpr std::uintptr_t kSePurgeEnableCallRva = 0x12BE843;
		constexpr std::uintptr_t kVrPurgeEnableCallRva = 0x12FC2C3;
		std::mutex trackerLock;
		LightAttachGate::Tracker tracker;
		std::atomic<bool> tracking{ false };
		std::atomic<bool> installed{ false };
		std::uintptr_t plainLightVtable = 0;
		std::atomic<bool> chainedTarget{ false };

		/** @brief Captures what the attach walk reads from the light and its scene node. */
		LightAttachGate::Signature MakeSignature(RE::ShadowSceneNode& a_node, RE::BSLight& a_light)
		{
			LightAttachGate::Signature signature{};
			std::size_t next = 0;
			const auto append = [&](const auto& a_value) {
				static_assert(sizeof(a_value) % sizeof(std::uint32_t) == 0);
				std::memcpy(&signature[next], &a_value, sizeof(a_value));
				next += sizeof(a_value) / sizeof(std::uint32_t);
			};

			RE::NiLight* niLight = a_light.light.get();
			append(niLight);
			if (niLight) {
				const auto& runtime = niLight->GetLightRuntimeData();
				append(niLight->world.translate);
				append(runtime.radius);
				append(runtime.fade);
				append(niLight->GetFlags());
			}
			append(a_light.worldTranslate);
			append(a_light.portalGraph);
			append(a_node.GetRuntimeData().portalGraph);
			return signature;
		}

		struct AttachmentSnapshot
		{
			std::array<std::uint32_t, LightAttachSurvey::AttachmentAudit::ListCount> counts{};
			std::array<const void*, 64> rooms{};
			std::array<const void*, 64> portalRoomNodes{};
			std::uint32_t lodDimmerBits{};
			bool affectsWater{};
			bool global{};
			bool incomplete{};
		};

		AttachmentSnapshot CaptureAttachments(const RE::BSLight& a_light)
		{
			AttachmentSnapshot snapshot;
			snapshot.counts = {
				a_light.geomList.size(), a_light.rooms.size(), a_light.portals.size(), a_light.portalSharedNodes.size()
			};
			snapshot.lodDimmerBits = std::bit_cast<std::uint32_t>(a_light.lodDimmer);
			snapshot.affectsWater = a_light.affectWater;
			// Mirror IsGlobalLight and UpdateLights. Global lights do not consult these lists.
			snapshot.global = !a_light.portalStrict && a_light.portalGraph;
			if (snapshot.global)
				return snapshot;
			snapshot.incomplete = a_light.rooms.size() > snapshot.rooms.size() || a_light.portals.size() > snapshot.portalRoomNodes.size();
			if (!snapshot.incomplete) {
				for (std::uint32_t i = 0; i < a_light.rooms.size(); ++i)
					snapshot.rooms[i] = a_light.rooms[i];
				for (std::uint32_t i = 0; i < a_light.portals.size(); ++i) {
					const auto* portal = a_light.portals[i];
					snapshot.portalRoomNodes[i] = portal ? portal->portalSharedNode.get() : nullptr;
				}
			}
			return snapshot;
		}

		LightAttachSurvey::AttachmentAudit CompareAttachments(const AttachmentSnapshot& before, const AttachmentSnapshot& after)
		{
			using enum LightAttachSurvey::AttachmentAudit::List;
			const bool incomplete = before.incomplete || after.incomplete;
			const bool membershipChanged = !before.global && !after.global && !incomplete &&
			                               (before.counts[Rooms] != after.counts[Rooms] || before.counts[Portals] != after.counts[Portals] ||
			                                   before.rooms != after.rooms || before.portalRoomNodes != after.portalRoomNodes);
			const bool lightInputsChanged = before.lodDimmerBits != after.lodDimmerBits || before.affectsWater != after.affectsWater;
			return { before.counts, after.counts, before.global != after.global, membershipChanged, incomplete, lightInputsChanged };
		}

		struct DynamicLightEnable
		{
			static void thunk(RE::ShadowSceneNode* a_node, RE::BSLight* a_light)
			{
				if (LightAttachSurvey::active.load(std::memory_order_relaxed) && Observe(a_node, a_light))
					return;

				auto& feature = globals::features::lightLimitFix;
				// Cell loads reuse light addresses, so tracking restarts after every loading screen.
				if (!feature.loaded || !feature.settings.SkipRedundantLightAttach || globals::state->isLoadingMenuOpen) {
					if (tracking.exchange(false)) {
						std::lock_guard lock(trackerLock);
						tracker.Clear();
					}
					func(a_node, a_light);
					return;
				}

				// Menu 3D (inventory, books, lockpicking) runs through shadowSceneNode[1], where LLF reads per-geometry light lists.
				if (a_node != globals::game::smState->shadowSceneNode[0]) {
					func(a_node, a_light);
					return;
				}

				// Gates plain BSLights only. A vtable read, not virtual IsShadowLight(): a chained crash-fix guard may yet skip a freed light.
				if (!a_light || *reinterpret_cast<const std::uintptr_t*>(a_light) != plainLightVtable) {
					if (a_light) {
						std::lock_guard lock(trackerLock);
						tracker.Forget(a_light);
					}
					func(a_node, a_light);
					return;
				}

				tracking = true;
				bool walk;
				{
					const auto frame = globals::state->frameCountAtomic.load(std::memory_order_relaxed);
					const auto before = MakeSignature(*a_node, *a_light);
					std::lock_guard lock(trackerLock);
					walk = tracker.ShouldWalk(a_light, before, frame, RefreshFrames);
				}
				if (!walk) {
					return;
				}

				func(a_node, a_light);
				const auto after = MakeSignature(*a_node, *a_light);
				std::lock_guard lock(trackerLock);
				tracker.RecordWalk(a_light, after);
			}

			static LightAttachSurvey::Path Classify(RE::ShadowSceneNode* a_node, RE::BSLight* a_light)
			{
				using enum LightAttachSurvey::Path;
				if (chainedTarget.load(std::memory_order_relaxed))
					return ChainedTarget;
				if (!globals::features::lightLimitFix.loaded)
					return Inactive;
				if (globals::state->isLoadingMenuOpen)
					return Loading;
				if (!a_node || a_node != globals::game::smState->shadowSceneNode[0])
					return OtherScene;
				if (!a_light || *reinterpret_cast<const std::uintptr_t*>(a_light) != plainLightVtable)
					return NonPlainLight;
				return WouldWalk;
			}

			static bool Observe(RE::ShadowSceneNode* a_node, RE::BSLight* a_light)
			{
				const auto path = Classify(a_node, a_light);
				const auto frame = globals::state->frameCountAtomic.load(std::memory_order_relaxed);
				const auto before = path == LightAttachSurvey::Path::WouldWalk ?
				                        MakeSignature(*a_node, *a_light) :
				                        LightAttachGate::Signature{};
				const auto call = LightAttachSurvey::Begin(path, a_light, frame, before,
					globals::features::lightLimitFix.settings.SkipRedundantLightAttach);
				if (call.generation == 0)
					return false;

				// Start the normal gate cold after this diagnostic window.
				if (tracking.exchange(false)) {
					std::lock_guard lock(trackerLock);
					tracker.Clear();
				}
				if (call.skip)
					return true;

				if (call.audit) {
					const auto attachmentsBefore = CaptureAttachments(*a_light);
					const auto elapsed = TimedWalk(a_node, a_light);
					const auto after = MakeSignature(*a_node, *a_light);
					const auto audit = CompareAttachments(attachmentsBefore, CaptureAttachments(*a_light));
					LightAttachSurvey::Complete(call, a_light, frame, elapsed, before, after, audit);
					return true;
				}
				const auto elapsed = TimedWalk(a_node, a_light);
				const auto after = call.Predicted() ? MakeSignature(*a_node, *a_light) : LightAttachGate::Signature{};
				LightAttachSurvey::Complete(call, a_light, frame, elapsed, before, after, {});
				return true;
			}

			static std::uint64_t TimedWalk(RE::ShadowSceneNode* a_node, RE::BSLight* a_light)
			{
				using Clock = std::chrono::steady_clock;
				const auto start = Clock::now();
				func(a_node, a_light);
				return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
			}

			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	bool IsSupported()
	{
		return installed.load(std::memory_order_relaxed);
	}

	bool IsDirectCall()
	{
		return IsSupported() && !chainedTarget.load(std::memory_order_relaxed);
	}

	void Install()
	{
		const auto callSite = REL::Module::IsAE() ?
		                          REL::RelocationID(99701, 106335).address() + kDynamicEnableCallOffset :
		                          REL::Offset(REL::Module::IsVR() ? kVrPurgeEnableCallRva : kSePurgeEnableCallRva).address();
		// Another plugin's hook here (e.g. Shadow Scene Node Crash Fix) is kept as the next link, so its guard still runs on walks.
		const bool hooked = Util::VersionedRelocation::IsCallHookedByPlugin(callSite);
		if (!hooked && !Util::VersionedRelocation::IsCallTo(callSite, REL::RelocationID(99708, 106342).address())) {
			logger::warn("[LLF] Light attach gate not applied: unexpected code at the per-frame light enable (unverified runtime)");
			return;
		}
		plainLightVtable = RE::VTABLE_BSLight[0].address();
		chainedTarget.store(hooked, std::memory_order_relaxed);
		stl::write_thunk_call<DynamicLightEnable>(callSite);
		installed = true;
		logger::info("[LLF] Installed light attach gate{}", hooked ? ", chained onto another plugin's hook" : "");
	}
}
