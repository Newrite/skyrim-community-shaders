#include "WaterReflectionCubemapFix.h"

#include "Globals.h"
#include "LabWaterCadence.h"
#include "State.h"
#include <nlohmann/json.hpp>
#include <bit>
#include <chrono>
#include <mutex>

namespace
{
	// Bounded diagnostics. Preserve native camera calls and scene clean-up.
	// A zero face mask skips the six raster branches only (SE 1.5.97).
	using Clock = std::chrono::steady_clock;
	struct CubemapTrial
	{
		Clock::time_point deadline{};
		int mode{};
		uint32_t calls{}, forced{}, two{}, kept{}, requested{}, reduced{}, resets{}, lastFrame{};
		uint32_t frames{}, changedFrames{}, emptyCalls{}, changedAt{};
		RE::NiAVObject* camera{};
		RE::TESWorldSpace* world{};
		RE::NiPoint3 position{};
		std::array<uint32_t, 6> ageBase{}, updates{}, requests{};
		std::array<uint32_t, 64> masks{};
		uint32_t valid{}, maxAge{}, frameMask{}, deferred{}, hold{};
		LabWater::Cadence adaptive;
	};
	CubemapTrial trial{};
	std::mutex trialMutex;
	std::atomic<bool> trialActive{};
	std::atomic<uint64_t> clearEpoch{};
	bool Running()
	{
		if (!trialActive.load(std::memory_order_relaxed))
			return false;
		if (Clock::now() < trial.deadline)
			return true;
		trialActive.store(false, std::memory_order_relaxed);
		return false;
	}

	LabWater::View CaptureView(RE::NiAVObject* camera, const RE::PlayerCharacter* player,
		const RE::TESWorldSpace* world, bool exterior)
	{
		LabWater::View view{};
		view.menu = globals::state->IsMainOrLoadingMenuOpen() || globals::state->isMapMenuOpen ||
		            globals::state->IsPausedOrMenuOpen(globals::game::ui);
		auto* sky = globals::game::sky;
		auto* renderer = globals::game::renderer;
		auto* cell = player ? player->GetParentCell() : nullptr;
		if (!cell || !world || !sky || !renderer || !sky->sun || !sky->sun->root || !sky->root ||
			sky->mode.get() != RE::Sky::Mode::kFull || !sky->currentWeather)
			return view;

		view.scene = { camera, cell, world };
		view.exterior = exterior;
		view.weather = { sky->currentWeather, sky->lastWeather };
		view.clearEpoch = clearEpoch.load(std::memory_order_relaxed);
		auto& cube = renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS];
		view.targets[0] = cube.texture;
		view.targets[1] = cube.SRV;
		for (std::size_t i = 0; i < std::size(cube.cubeSideRTV); ++i)
			view.targets[2 + i] = cube.cubeSideRTV[i];

		const auto position = camera->world.translate;
		view.position = { position.x, position.y, position.z };
		const auto sun = sky->sun->root->world.translate - sky->root->world.translate;
		const float length = sun.Length();
		if (!std::isfinite(length) || length < 1.f)
			return view;
		view.light[0] = sun.x / length;
		view.light[1] = sun.y / length;
		view.light[2] = sun.z / length;
		std::size_t index = 3;
		for (const auto& axis : sky->directionalAmbientColors) {
			for (const auto& color : axis) {
				view.light[index++] = color.red;
				view.light[index++] = color.green;
				view.light[index++] = color.blue;
			}
		}
		view.weatherPct = sky->currentWeatherPct;
		view.gameHour = sky->currentGameHour;
		view.flash = sky->flash;
		const auto finite = [](float x) { return std::isfinite(x); };
		view.valid = std::all_of(view.position.begin(), view.position.end(), finite) &&
		             std::all_of(view.light.begin(), view.light.end(), finite) &&
		             finite(view.weatherPct) && finite(view.gameHour) && finite(view.flash) &&
		             std::abs(view.flash) < 0.02f &&
		             std::all_of(view.targets.begin(), view.targets.end(), [](const void* target) { return target != nullptr; });
		return view;
	}

	int ChooseAdaptiveFaces(RE::NiAVObject* camera, RE::PlayerCharacter* player,
		RE::TESWorldSpace* world, bool exterior, uint32_t frame, uint32_t mask)
	{
		auto& t = trial;
		if (!t.calls || t.lastFrame != frame) {
			++t.frames;
			t.lastFrame = frame;
		}
		const auto view = CaptureView(camera, player, world, exterior);
		const double now = std::chrono::duration<double, std::milli>(Clock::now().time_since_epoch()).count();
		const auto before = t.adaptive.resetCount;
		const auto predicted = t.adaptive.Select(view, frame, now, mask);
		const auto output = t.mode == 4 ? mask : predicted;
		if (output != mask && (!t.changedFrames || t.changedAt != frame)) {
			++t.changedFrames;
			t.changedAt = frame;
		}
		t.emptyCalls += output == 0;
		if (t.adaptive.resetCount != before)
			t.valid = 0;
		t.resets = t.adaptive.resetCount;
		const auto count = std::popcount(mask);
		++t.calls;
		t.forced += exterior;
		t.two += count == 2;
		t.requested += count;
		++t.masks[mask];
		t.reduced += output != mask;
		t.adaptive.appliedSkippedFaces += std::popcount(mask & ~output);
		for (uint32_t i = 0; i < 6; ++i) {
			const auto bit = 1u << i;
			t.requests[i] += (mask & bit) != 0;
			if (output & bit) {
				if (t.valid & bit)
					t.maxAge = (std::max)(t.maxAge, frame - t.ageBase[i]);
				++t.updates[i];
				t.ageBase[i] = frame;
			}
		}
		t.valid |= output;
		t.kept += std::popcount(output);
		return static_cast<int>(output);
	}

	int ChooseFaces(RE::NiAVObject* camera, int faces)
	{
		std::lock_guard lock(trialMutex);
		if (!Running() || !camera || faces < 1 || faces > 63)
			return faces;
		auto& t = trial;
		const auto frame = globals::state->frameCount;
		const auto mask = static_cast<uint32_t>(faces);
		const auto position = camera->world.translate;
		auto* player = RE::PlayerCharacter::GetSingleton();
		auto* world = player ? player->GetWorldspace() : nullptr;
		const bool exterior = WaterReflectionCubemapFix::IsForcedExteriorPass();
		if (t.mode >= 3)
			return ChooseAdaptiveFaces(camera, player, world, exterior, frame, mask);
		const bool cut = t.camera != camera || !world || world != t.world || frame - t.lastFrame > 2 ||
		                 (position - t.position).Length() > 32.f || !std::isfinite(position.Length()) ||
		                 globals::state->IsMainOrLoadingMenuOpen() || globals::state->isMapMenuOpen;
		if (cut) {
			++t.resets;
			t.valid = t.frameMask = t.deferred = 0;
			t.hold = 6;
		} else if (frame != t.lastFrame) {
			t.frameMask = 0;
			if (t.hold)
				--t.hold;
		}
		uint32_t output = mask;
		const auto count = std::popcount(mask);
		++t.calls;
		t.forced += exterior;
		t.two += count == 2;
		t.requested += count;
		++t.masks[mask];
		const bool canReuse = t.mode && !cut && !t.hold && (t.valid & mask) == mask && !(t.deferred & mask);
		const uint32_t maxGap = t.mode == 1 ? 4u : 6u;
		if (canReuse && count == 1 && t.frameMask && !(t.frameMask & mask)) {
			// TESWaterReflections normally makes two one-face calls. Leave at
			// least one face fresh on every frame. Defer a given face only once.
			if (frame - t.ageBase[std::countr_zero(mask)] < maxGap) {
				output = 0;
				++t.reduced;
			}
		} else if (canReuse && count == 2 && frame != t.lastFrame) {
			const auto low = mask & (~mask + 1u);
			const auto high = mask ^ low;
			const auto loAge = frame - t.ageBase[std::countr_zero(low)];
			const auto hiAge = frame - t.ageBase[std::countr_zero(high)];
			// Keep the older of two requested sides.
			if ((std::min)(loAge, hiAge) < maxGap) {
				output = loAge >= hiAge ? low : high;
				++t.reduced;
			}
		}
		for (uint32_t i = 0; i < 6; ++i) {
			if (mask & (1u << i))
				++t.requests[i];
			if (output & (1u << i)) {
				if (t.valid & (1u << i))
					t.maxAge = (std::max)(t.maxAge, frame - t.ageBase[i]);
				++t.updates[i];
				t.ageBase[i] = frame;
			}
		}
		t.valid |= output;
		t.frameMask |= output;
		t.deferred = (t.deferred | mask) & ~output;
		t.kept += std::popcount(output);
		t.camera = camera;
		t.position = position;
		t.world = world;
		t.lastFrame = frame;
		return static_cast<int>(output);
	}

	/** @brief Builds a dynamic cubemap reflection the way TESWaterReflections' constructor builds an exterior water's, with no water material. */
	RE::TESWaterReflections* CreateDynamicReflections()
	{
		auto* reflections = RE::malloc<RE::TESWaterReflections>();
		if (!reflections)
			return nullptr;
		std::memset(static_cast<void*>(reflections), 0, sizeof(RE::TESWaterReflections));
		*reinterpret_cast<std::uintptr_t*>(reflections) = RE::VTABLE_TESWaterReflections[0].address();
		stl::atomic_ref objectCount{ *RE::NiRefObject::GetTotalObjectCount() };
		++objectCount;

		reflections->flags.set(RE::TESWaterReflections::Flags::kDynamicCubemap);
		for (std::uint32_t side = 0; side < std::size(reflections->cubeMapSides); ++side)
			reflections->cubeMapSides[side] = { side, 0.0f };
		reflections->IncRefCount();
		return reflections;
	}
}

void WaterReflectionCubemapFix::Install()
{
	stl::detour_thunk<Main_RenderWaterEffects>(REL::RelocationID(35561, 36560));
	stl::write_vfunc<0x6, BSWaterShader_SetupGeometry>(RE::VTABLE_BSWaterShader[0]);
	stl::write_vfunc<0x35, BSCubeMapCamera_RenderCubemap>(RE::VTABLE_BSCubeMapCamera[0]);
}

void WaterReflectionCubemapFix::ResetCubemapOnSceneChange()
{
	const auto tes = RE::TES::GetSingleton();
	const auto renderer = globals::game::renderer;
	const auto context = globals::d3d::context;
	if (!tes || !renderer || !context)
		return;

	const auto interiorCell = tes->interiorCell;
	const auto worldSpace = interiorCell ? nullptr : tes->GetRuntimeData2().worldSpace;
	static const RE::TESObjectCELL* previousInteriorCell = nullptr;
	static const RE::TESWorldSpace* previousWorldSpace = nullptr;
	static bool initialized = false;
	if (initialized && interiorCell == previousInteriorCell && worldSpace == previousWorldSpace)
		return;

	auto& reflections = renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS];
	for (auto* rtv : reflections.cubeSideRTV)
		if (!rtv)
			return;

	const float clear[4]{};
	for (auto* rtv : reflections.cubeSideRTV)
		context->ClearRenderTargetView(REX::W32::AsReal(rtv), clear);

	previousInteriorCell = interiorCell;
	previousWorldSpace = worldSpace;
	initialized = true;
	clearEpoch.fetch_add(1, std::memory_order_relaxed);
}

void WaterReflectionCubemapFix::RenderExteriorCubemap()
{
	// Dynamic Cubemaps and IBL read the cubemap every frame outdoors, but the engine renders it only for dynamic-cubemap water
	const auto sky = globals::game::sky;
	const auto state = globals::state;
	if (!sky || sky->mode.get() != RE::Sky::Mode::kFull || state->isMapMenuOpen || lastCubemapFrame == state->frameCount)
		return;

	const auto player = RE::PlayerCharacter::GetSingleton();
	const auto waterSystem = RE::TESWaterSystem::GetSingleton();
	if (!player || !player->GetParentCell() || !waterSystem)
		return;

	if (!exteriorReflections)
		exteriorReflections = CreateDynamicReflections();
	if (!exteriorReflections)
		return;

	// TESWaterSystem::Update holds this lock while it updates the water's own reflections
	RE::BSSpinLockGuard guard(waterSystem->lock);
	const bool previousPass = std::exchange(forcedExteriorPass, true);
	const SKSE::stl::scope_exit restore([previousPass]() noexcept { forcedExteriorPass = previousPass; });
	exteriorReflections->UpdateActor();
}

void WaterReflectionCubemapFix::Main_RenderWaterEffects::thunk()
{
	ResetCubemapOnSceneChange();
	func();
	RenderExteriorCubemap();
}

void WaterReflectionCubemapFix::BSWaterShader_SetupGeometry::thunk(RE::BSShader* shader, RE::BSRenderPass* pass, uint32_t renderFlags)
{
	func(shader, pass, renderFlags);

	const auto tes = RE::TES::GetSingleton();
	const auto renderer = globals::game::renderer;
	const auto shadowState = globals::game::shadowState;
	if (!tes || !renderer || !shadowState || globals::state->isMapMenuOpen)
		return;

	const auto& reflections = renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS];
	if (!REX::W32::AsReal(reflections.SRV) || REX::W32::AsReal(shadowState->GetRuntimeData().PSTexture[3]) != REX::W32::AsReal(reflections.SRV))
		return;

	if (!tes->interiorCell) {
		const auto player = RE::PlayerCharacter::GetSingleton();
		const auto cell = player ? player->GetParentCell() : nullptr;
		if (!cell || !cell->IsInteriorCell())
			return;
	}

	shadowState->SetPSTexture(3, nullptr);
}

void WaterReflectionCubemapFix::BSCubeMapCamera_RenderCubemap::thunk(RE::NiAVObject* camera, int faces, bool a3, bool a4, bool a5)
{
	lastCubemapFrame = globals::state->frameCount;
	if (trialActive.load(std::memory_order_relaxed))
		faces = ChooseFaces(camera, faces);
	func(camera, faces, a3, a4, a5);
}

nlohmann::json WaterReflectionCubemapFix::LabControl(const nlohmann::json& args)
{
	std::lock_guard lock(trialMutex);
	const auto action = args.value("action", "status");
	if (action == "start") {
		const auto mode = args.value("mode", 0), ms = args.value("milliseconds", 8000);
		if (Running() || mode < 0 || mode > 4 || ms < 100 || ms > (mode >= 3 ? 70000 : 15000) || REL::Module::get().version() != SKSE::RUNTIME_SSE_1_5_97)
			return { { "error", "Expected idle SE 1.5.97, mode 0..4, 100..15000 ms (70000 for adaptive modes)" } };
		trial = {};
		trial.mode = mode;
		trial.deadline = Clock::now() + std::chrono::milliseconds(ms);
		trialActive.store(true, std::memory_order_relaxed);
	} else if (action == "stop") {
		trialActive.store(false, std::memory_order_relaxed);
	} else if (action != "status") {
		return { { "error", "Expected start, status or stop" } };
	}
	const auto& t = trial;
	nlohmann::json result{ { "active", Running() }, { "mode", t.mode }, { "calls", t.calls }, { "forced", t.forced },
		{ "two", t.two }, { "requested", t.requested }, { "kept", t.kept }, { "reduced", t.reduced },
		{ "resets", t.resets }, { "requests", t.requests }, { "updates", t.updates }, { "masks", t.masks }, { "maxAge", t.maxAge } };
	if (t.mode >= 3) {
		const auto& a = t.adaptive;
		constexpr std::array resetNames{ "scene", "target", "weather", "lighting", "motion", "gap", "menu" };
		constexpr std::array keepNames{ "startup", "untracked", "invalid", "stale", "deferred", "coverage", "motion", "lighting" };
		nlohmann::json resetReasons = nlohmann::json::object(), keepReasons = nlohmann::json::object();
		for (std::size_t i = 0; i < resetNames.size(); ++i)
			resetReasons[resetNames[i]] = a.resets[i];
		for (std::size_t i = 0; i < keepNames.size(); ++i)
			keepReasons[keepNames[i]] = a.keeps[i];
		result["adaptive"] = { { "shadow", t.mode == 4 }, { "frames", t.frames }, { "changedFrames", t.changedFrames },
			{ "emptyCalls", t.emptyCalls }, { "skippedFaces", a.skippedFaces },
			{ "servicedFaces", a.servicedFaces }, { "appliedSkippedFaces", a.appliedSkippedFaces },
			{ "maxSkippedAgeMs", a.maxSkippedAgeMs }, { "maxWindowMs", a.maxWindowMs },
			{ "maxPaybackAgeMs", a.maxPaybackAgeMs }, { "latePaybacks", a.latePaybacks },
			{ "resetReasons", std::move(resetReasons) }, { "keepReasons", std::move(keepReasons) } };
	}
	return result;
}
