#include "Runtime.h"
#include "Controller.h"
#include "LabShadow.h"
#include "Motion/Motion.h"
#include "Owners/OrdinaryFast.h"
#include "Shadows/SourcePlan.h"
#include "Lifecycle.h"
#include "Lighting/RigidLighting.h"
#include "Shadows/CasterPlan.h"

namespace FramePipeline::Detail
{
	constinit std::atomic<Serial> active{};
	constinit std::atomic<Serial> generation{ 1 };
	constinit std::atomic_bool terminal{};

	Controller<Report>& Requests() noexcept
	{
		static Controller<Report> requests(active, terminal);
		return requests;
	}

	namespace
	{
		constinit std::atomic<DWORD> renderer{};
		constinit std::atomic<DWORD> mainThread{};
		constinit std::atomic_bool closed{};
		// Workers never have static destructors. Only the verified pre-shutdown owner joins them.
		Trial* trial{};
		Serial currentFrameSerial{}, deviceGeneration{}, currentSceneSerial{};
		const void* device{};
		const void* cell{};
		bool gameplay{}, lightingStarted{};
		constinit std::atomic_bool dataReady{};

		bool Owner() noexcept
		{
			return renderer.load(std::memory_order_acquire) == GetCurrentThreadId() && !closed.load();
		}

		SceneGeneration Stamp() noexcept
		{
			if (!Owner() || !gameplay || currentSceneSerial != generation.load())
				return {};
			return { currentFrameSerial, currentSceneSerial, deviceGeneration, 0 };
		}

		void Shutdown() noexcept
		{
			closed.store(true, std::memory_order_release);
			terminal.store(true, std::memory_order_release);
			active.store(0);
			Shadows::ShutdownCasterPlan();
			Lighting::Stop();
			if (trial && !trial->busy && (!trial->owner || trial->owner == GetCurrentThreadId())) {
				trial->Reset();
				if (trial->worker)
					trial->worker->Stop();
				if (trial->resources) {
					trial->resources->pyramid.Close();
					trial->resources->atlas.Close();
				}
				delete std::exchange(trial, nullptr);
			}
			if (Requested())
				Sources::RevokeDevice();
		}

		void Tick(bool eligible) noexcept
		{
			if (trial && trial->started) {
				try {
					trial->Finish(currentFrameSerial, eligible);
				} catch (...) {
					trial->Abort("frameException");
					trial->Reset();
				}
				Requests().Publish(trial->output, !trial->started);
				return;
			}
			if (trial && trial->proofCount && trial->scene.scene != currentSceneSerial)
				trial->DiscardProofs();
			if (!eligible || !active.load(std::memory_order_acquire))
				return;
			const auto arm = Requests().Take(GetTickCount64(), currentSceneSerial);
			if (!arm)
				return;
			const char* reason = "invalidProofOrState";
			try {
				if (!trial)
					trial = new Trial{};
				if (trial->Initialize(*arm, currentFrameSerial, currentSceneSerial)) {
					Requests().Publish(trial->output, false);
					return;
				}
				if (trial->output.options.id == arm->id)
					reason = trial->output.reason;
			} catch (...) {
				reason = "initializationException";
			}
			if (trial) {
				trial->Reset();
				trial->DiscardProofs();
			}
			Report failure{};
			failure.options = *arm;
			failure.reason = reason;
			Requests().Publish(failure, true);
		}
	}
}

namespace FramePipeline
{
	using namespace Detail;

	bool Requested() noexcept
	{
		static const bool requested = REL::Module::get().version() == SKSE::RUNTIME_SSE_1_5_97 && Sources::Requested();
		return requested;
	}

	std::size_t Reserve() noexcept
	{
		const auto experiments = Shadows::ReserveCasterPlan() + Lighting::Reserve() +
		                         (Requested() ? Sources::TrampolineReserve() + Owners::Reserve() : 0);
		return (experiments ? Lifecycle::Reserve() + experiments : 0) +
		       Shadows::ReserveSourcePlan() + Owners::OrdinaryFast::Reserve();
	}

	void BeforeDevice()
	{
		// This runs in SKSEPlugin_Load before the factory hook. Its thread is diagnostic.
		mainThread.store(GetCurrentThreadId(), std::memory_order_release);
		if (Requested() || Shadows::ReserveCasterPlan() || Lighting::Reserve())
			(void)Lifecycle::Install(&Shutdown);
		if (Requested())
			(void)Sources::Install();
	}

	void DataLoaded()
	{
		logger::info("[FramePipeline] Startup thread {}, DataLoaded thread {}", mainThread.load(), GetCurrentThreadId());
		Shadows::InstallSourcePlan();
		Owners::OrdinaryFast::Install();
		if (Lifecycle::Status() == Lifecycle::State::Installed)
			Shadows::InstallCasterPlan();
		if (Requested())
			(void)Owners::Install();
		if (Lighting::Requested())
			(void)Lighting::Install(&Stamp);
		dataReady.store(true, std::memory_order_release);
	}

	void InvalidateScene() noexcept
	{
		generation.fetch_add(1, std::memory_order_acq_rel);
	}

	void Frame(bool inGame, bool healthy) noexcept
	{
		const bool sample = Motion::Active();
		const bool shadow = LabShadow::Busy();
		if ((!sample && !shadow && !Requested() && !Shadows::CasterPlanRequested() && !Shadows::SourcePlanRequested() &&
		     !Lighting::Requested()) || closed.load())
			return;
		LARGE_INTEGER presented{};
		if (sample || shadow)
			QueryPerformanceCounter(&presented);
		const auto tid = GetCurrentThreadId();
		const auto* currentDevice = globals::d3d::device;
		const bool validPresent = healthy && currentDevice && globals::d3d::context;
		// Loading screens submit successful Presents on an auxiliary thread. Only the
		// engine owner can publish a scene, and no new owner is elected by a menu.
		const bool haveGame = inGame && validPresent && dataReady.load(std::memory_order_acquire);
		const auto* game = haveGame ? RE::Main::GetSingleton() : nullptr;
		const bool engineOwner = game && game->GetMainRuntimeData().threadID == tid;
		const void* location{};
		if (engineOwner) {
			if (auto* player = RE::PlayerCharacter::GetSingleton())
				location = player->GetParentCell();
		}
		const bool eligible = engineOwner && location;
		DWORD expected = renderer.load(std::memory_order_acquire);
		if (!expected) {
			if (!eligible)
				return;
			if (renderer.compare_exchange_strong(expected, tid, std::memory_order_acq_rel)) {
				logger::info("[FramePipeline] Gameplay Present thread {}, startup {}, engine {}", tid,
					mainThread.load(), game->GetMainRuntimeData().threadID);
				expected = tid;
			}
		}
		if (expected != tid) {
			// A foreign Present invalidates outstanding work. Do not write the owner's
			// trial, context, actor, recorder or worker state from this thread.
			if (validPresent) {
				InvalidateScene();
				if (engineOwner || active.load(std::memory_order_acquire)) {
					terminal.store(true, std::memory_order_release);
					active.store(0, std::memory_order_release);
				}
			}
			return;
		}
		if (device != currentDevice || cell != location || gameplay != eligible || !healthy) {
			if (device != currentDevice)
				++deviceGeneration;
			InvalidateScene();
		}
		device = currentDevice;
		gameplay = eligible;
		cell = location;
		++currentFrameSerial;
		currentSceneSerial = generation.load(std::memory_order_acquire);
		if (shadow)
			LabShadow::TagPrimaryPresent(currentFrameSerial, currentSceneSerial, presented.QuadPart, eligible);
		if (Lighting::Requested() && eligible && !lightingStarted)
			lightingStarted = Lighting::Start();
		if (Shadows::CasterPlanRequested())
			Shadows::PublishCasterFrame(currentFrameSerial, currentSceneSerial, eligible);
		if (Shadows::SourcePlanRequested())
			Shadows::PublishSourceFrame(eligible);
		const bool counted = sample && trial && trial->started;
		if (Requested())
			Tick(eligible);
		if (sample) {
			const auto pose = eligible ? Motion::ReadSample(presented.QuadPart, currentFrameSerial, currentSceneSerial, true) :
				Motion::Sample{ .qpc = static_cast<Serial>(presented.QuadPart), .frame = currentFrameSerial,
					.scene = currentSceneSerial, .gameplay = inGame && validPresent };
			Motion::Frame(pose, counted ? trial->Settings().id : 0, counted ? &trial->output.totals : nullptr);
		}
	}

	bool CaptureDepth() noexcept
	{
		return active.load(std::memory_order_acquire) && Owner() && trial && trial->started;
	}

	void BeginDepth(Serial epoch) noexcept
	{
		if (!Requested() || !Owner() || !trial || !trial->started)
			return;
		try {
			trial->OpenDepth(epoch);
			auto& world = UtilityWorldCapture::thread;
			if (trial->output.setupSieve.enabled && trial->capturing && trial->depthEpoch == epoch &&
			    !UtilityWorldCapture::reach.nesting) {
				world.skippedSetups = 0;
				world.setupFilter = &trial->setupFilter;
			}
		} catch (...) {
			trial->Abort("openDepthException");
		}
	}

	void EndDepth(Serial epoch) noexcept
	{
		if (Requested() && Owner() && trial && trial->started) {
			auto& world = UtilityWorldCapture::thread;
			if (trial->output.setupSieve.enabled) {
				trial->output.setupSieve.skippedSetups += std::exchange(world.skippedSetups, 0u);
				world.setupFilter = nullptr;
				world.setupNegative = world.setupNative = 0;
			}
			trial->CloseDepth(epoch);
		}
	}

	bool Indexed(const UtilityWorldCapture::Pending* capture, ID3D11DeviceContext* context,
		OriginalDraw original, bool exclusive, std::uint32_t& suffix, std::uint32_t setupNegative) noexcept
	{
		if (!Owner() || !trial || !trial->capturing)
			return false;
		try {
			const auto consumed = trial->Process(capture, context, original, exclusive, suffix, setupNegative);
			if (!consumed && capture)
				++trial->output.totals.original;
			return consumed;
		} catch (...) {
			trial->Abort("captureException");
			// Issuing functions are noexcept and restore their bindings before returning.
			return trial->privateState;
		}
	}

	bool ForwardSuffix(std::uint32_t ordinal, ID3D11DeviceContext* ctx, OriginalDraw original,
		UINT count, UINT first, INT base) noexcept
	{
		return Owner() && trial && trial->ForwardSuffix(ordinal, ctx, original, count, first, base);
	}
}
