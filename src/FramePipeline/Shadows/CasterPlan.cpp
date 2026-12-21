#include "CasterPlan.h"
#include "CasterPlanCore.h"
#include "../Lifecycle.h"

#include <atomic>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <utility>

namespace FramePipeline::Shadows
{
	namespace
	{
		using namespace Detail;
		using Culler = RE::BSCullingProcess;
		using Context = Culler::CullingContext;
		constexpr uintptr_t GatherCall = 0x1305388;
		constexpr uintptr_t SphereCall = 0xD50F02;
		constexpr uintptr_t SphereEntry = 0xC79410;
		constexpr uintptr_t RigidTable = 0x1766FF8;
		constexpr uintptr_t LightingTable = 0x185C600;
		constexpr std::array<uint8_t, 5> NativeGather{ 0xE8, 0x23, 0x18, 0xFD, 0xFF };
		constexpr std::array<uint8_t, 5> NativeSphere{ 0xE8, 0x09, 0x85, 0xF2, 0xFF };
		static_assert(sizeof(Words) == sizeof(RE::NiBound));
		static_assert(sizeof(Planes) == sizeof(decltype(RE::NiFrustumPlanes::cullingPlanes)));
		constexpr std::size_t RequiredTrampoline = 2 * 14;
		enum class Mode { Off, Observe, Apply };

		Mode StartupMode() noexcept
		{
			static const auto mode = []() noexcept {
				if (REL::Module::get().version() != SKSE::RUNTIME_SSE_1_5_97)
					return Mode::Off;
				try {
					std::error_code error;
					const bool observe = std::filesystem::exists("Data/SKSE/Plugins/CommunityShaders/ShadowCasterPlan.observe", error);
					if (error)
						return Mode::Off;
					const bool apply = std::filesystem::exists("Data/SKSE/Plugins/CommunityShaders/ShadowCasterPlan.enable", error);
					if (error || observe == apply)
						return Mode::Off;
					return apply ? Mode::Apply : Mode::Observe;
				} catch (...) {
					return Mode::Off;
				}
			}();
			return mode;
		}

		struct Counters
		{
			std::atomic_uint64_t gathers{}, prunableCalls{}, captured{}, captureDrops{}, submitted{};
			std::atomic_uint64_t ready{}, certificates{}, candidates{}, exactRejects{}, appliedRejects{};

			CasterLaneStats Snapshot() const noexcept
			{
				return { gathers.load(std::memory_order_relaxed), prunableCalls.load(std::memory_order_relaxed),
					captured.load(std::memory_order_relaxed), captureDrops.load(std::memory_order_relaxed),
					submitted.load(std::memory_order_relaxed), ready.load(std::memory_order_relaxed),
					certificates.load(std::memory_order_relaxed), candidates.load(std::memory_order_relaxed),
					exactRejects.load(std::memory_order_relaxed), appliedRejects.load(std::memory_order_relaxed) };
			}
		};

		template <class T>
		T Read(uintptr_t address) noexcept
		{
			T value;
			std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(value));
			return value;
		}

		bool Readable(uintptr_t address, std::size_t count) noexcept
		{
			MEMORY_BASIC_INFORMATION info{};
			if (!VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info)) ||
				info.State != MEM_COMMIT || (info.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
				return false;
			const auto offset = address - reinterpret_cast<uintptr_t>(info.BaseAddress);
			return offset <= info.RegionSize && count <= info.RegionSize - offset;
		}

		bool Exact(uintptr_t address, std::size_t length, uint64_t expected) noexcept
		{
			if (!Readable(address, length))
				return false;
			const auto* bytes = reinterpret_cast<const uint8_t*>(address);
			uint64_t hash = 14695981039346656037ULL;
			for (std::size_t i = 0; i < length; ++i)
				hash = (hash ^ bytes[i]) * 1099511628211ULL;
			return hash == expected;
		}

		bool OwnsSphere(uintptr_t base, uintptr_t sco) noexcept
		{
			const auto entry = base + SphereEntry;
			if (Read<uint8_t>(entry) != 0xE9)
				return Exact(entry, 0x108, 0x2E362645E62812ABULL) &&
					Exact(base + 0x152D050, 4, 0x4D24F67F9DCD3A75ULL);
			const auto stub = entry + 5 + Read<int32_t>(entry + 1);
			return sco && Readable(stub, 14) &&
				Read<std::array<uint8_t, 6>>(stub) == std::array<uint8_t, 6>{ 0xFF, 0x25 } &&
				Read<uintptr_t>(stub + 6) == sco + 0x7170 &&
				Exact(sco + 0x7170, 0x14B, 0x808C1D13451BBC42ULL) &&
				Exact(sco + 0x321D0, 16, 0xED2C7C1ED19BB465ULL);
		}

		struct Lane
		{
			Counters stats;
			std::unique_ptr<Request> capture;
			std::mutex readyMutex;
			std::shared_ptr<const Plan> ready;

			std::shared_ptr<const Plan> TryReady() noexcept
			{
				std::unique_lock lock(readyMutex, std::try_to_lock);
				return lock.owns_lock() ? ready : nullptr;
			}
		};

		struct Runtime
		{
			std::array<Lane, CascadeCount> lanes;
			std::array<std::unique_ptr<Request>, CascadeCount> pending;
			std::mutex mutex;
			std::condition_variable cv;
			bool stopping{};
			bool work{};
			std::thread worker;
			uintptr_t base{};
			uintptr_t sco{};
			uintptr_t accumulatorTable{};
			std::array<uint8_t, 5> sphereOwner{};
			std::atomic<DWORD> renderThread{};
			std::atomic<Mode> mode{ Mode::Off };
			std::atomic<const char*> status{ "inactive" };
			std::atomic_uint64_t frames{}, invalidations{}, ownershipLosses{};
			uint64_t world{};
			uint64_t generation{};
			uint64_t frame{};
			bool eligible{};

			~Runtime() { Stop(); }

			void Stop() noexcept
			{
				if (worker.joinable()) {
					{
						std::lock_guard lock(mutex);
						stopping = true;
					}
					cv.notify_one();
					worker.join();
				}
			}

			void Run() noexcept
			{
				SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
				for (;;) {
					decltype(pending) batch;
					{
						std::unique_lock lock(mutex);
						cv.wait(lock, [&] { return work || stopping; });
						if (stopping)
							return;
						batch.swap(pending);
						work = false;
					}
					for (std::size_t i = 0; i < batch.size(); ++i) {
						if (!batch[i])
							continue;
						try {
							auto plan = std::make_shared<Plan>();
							Build(*batch[i], *plan);
							auto& lane = lanes[i];
							lane.stats.ready.fetch_add(1, std::memory_order_relaxed);
							lane.stats.certificates.fetch_add(plan->size, std::memory_order_relaxed);
							std::shared_ptr<const Plan> publication = std::move(plan);
							{
								std::lock_guard lock(lane.readyMutex);
								lane.ready.swap(publication);
							}
						} catch (const std::bad_alloc&) {
							continue;
						}
					}
				}
			}

			void Rotate(bool submit) noexcept
			{
				std::unique_lock lock(mutex, std::try_to_lock);
				for (std::size_t i = 0; i < lanes.size(); ++i) {
					auto& lane = lanes[i];
					if (!lane.capture)
						continue;
					if (submit && lock.owns_lock() && !pending[i] && lane.capture->count) {
						pending[i] = std::move(lane.capture);
						work = true;
						lane.stats.submitted.fetch_add(1, std::memory_order_relaxed);
					} else {
						lane.capture.reset();
						lane.stats.captureDrops.fetch_add(1, std::memory_order_relaxed);
					}
				}
				const bool wake = lock.owns_lock() && work;
				if (wake) {
					lock.unlock();
					cv.notify_one();
				}
			}
		};

		// SKSE does not unload this plugin. A process-lifetime instance avoids joining
		// a worker during DLL_PROCESS_DETACH while Windows holds the loader lock.
		std::atomic<Runtime*> runtime{};

		struct Scope
		{
			Scope*& active;
			Scope* previous;
			Runtime& state;
			Lane& lane;
			std::shared_ptr<const Plan> plan;
			bool apply{};
			CasterLaneStats stats;

			Scope(Scope*& activeScope, Runtime& owner, Lane& current, bool applyMode) noexcept :
				active(activeScope), previous(std::exchange(active, this)), state(owner), lane(current),
				plan(current.TryReady()), apply(applyMode) {}

			~Scope()
			{
				active = previous;
				lane.stats.gathers.fetch_add(1, std::memory_order_relaxed);
				lane.stats.prunableCalls.fetch_add(stats.prunableCalls, std::memory_order_relaxed);
				lane.stats.captured.fetch_add(stats.captured, std::memory_order_relaxed);
				lane.stats.captureDrops.fetch_add(stats.captureDrops, std::memory_order_relaxed);
				lane.stats.candidates.fetch_add(stats.candidates, std::memory_order_relaxed);
				lane.stats.exactRejects.fetch_add(stats.exactRejects, std::memory_order_relaxed);
				lane.stats.appliedRejects.fetch_add(stats.appliedRejects, std::memory_order_relaxed);
			}
		};
		thread_local Scope* scope{};

		struct Gather
		{
			static void thunk(Context* context, uint32_t mode, uint32_t selector)
			{
				auto& state = *runtime.load(std::memory_order_acquire);
				const auto currentMode = state.mode.load(std::memory_order_relaxed);
				if (currentMode != Mode::Off && state.renderThread.load(std::memory_order_relaxed) == GetCurrentThreadId() &&
					state.eligible && mode == 2 && selector == 0 && context && context->accumulator &&
					!context->doCustomCullPlanes && !context->useParabolicCulling &&
					Read<uintptr_t>(reinterpret_cast<uintptr_t>(context->accumulator.get())) == state.accumulatorTable &&
					Read<std::array<uint8_t, 5>>(state.base + SphereEntry) == state.sphereOwner) {
					const auto* accumulator = static_cast<RE::BSShaderAccumulator*>(context->accumulator.get());
					const auto* data = accumulator->GetFlatRuntimeData();
					if (data && data->isDirectionalShadowMap && static_cast<uint32_t>(data->renderMode) == 14 &&
						data->shadowMapIndex < state.lanes.size()) {
						Scope current(scope, state, state.lanes[data->shadowMapIndex],
							currentMode == Mode::Apply);
						func(context, mode, selector);
						return;
					}
				}
				auto* previous = std::exchange(scope, nullptr);
				func(context, mode, selector);
				scope = previous;
			}

			static inline REL::Relocation<decltype(thunk)> func;
		};

		bool RigidOpaque(const RE::NiAVObject* object, uintptr_t base) noexcept
		{
			if (Read<uintptr_t>(reinterpret_cast<uintptr_t>(object)) != base + RigidTable)
				return false;
			const auto& geometry = static_cast<const RE::BSTriShape*>(object)->GetGeometryRuntimeData();
			const auto* shader = geometry.shaderProperty.get();
			return !geometry.alphaProperty && !geometry.skinInstance && shader &&
				Read<uintptr_t>(reinterpret_cast<uintptr_t>(shader)) == base + LightingTable;
		}

		struct Sphere
		{
			static bool Reject(Culler* culler, RE::NiAVObject* object, int32_t alphaGroup) noexcept
			{
				if (!culler || !object || alphaGroup != -1 || culler->doCustomCullPlanes)
					return false;
				auto& current = *scope;
				auto& state = current.state;
				++current.stats.prunableCalls;

				const auto geometryToken = reinterpret_cast<uintptr_t>(object);
				const auto cullerToken = reinterpret_cast<uintptr_t>(culler);
				const auto* plan = current.plan.get();
				const bool planCandidate = plan && plan->view.Recent(state.generation, state.frame) &&
					plan->view.culler == cullerToken;
				const auto* certificate = planCandidate ? plan->Find(geometryToken) : nullptr;
				const bool refresh = !planCandidate || state.frame - plan->view.frame >= MaxAge - 1;
				if (!certificate && !refresh)
					return false;
				auto& capture = current.lane.capture;
				if (!certificate && capture && capture->count == RecordCapacity) {
					++current.stats.captureDrops;
					return false;
				}
				const auto& livePlanes = culler->planes.cullingPlanes;
				const uint32_t mxcsr = _mm_getcsr();
				const auto control = mxcsr & ~Status;
				const bool exactView = planCandidate && plan->view.control == control &&
					std::memcmp(&livePlanes, &plan->view.planes, sizeof(Planes)) == 0;
				if (!SupportedControl(mxcsr) || !RigidOpaque(object, state.base))
					return false;
				const auto sphere = Read<Words>(reinterpret_cast<uintptr_t>(&object->worldBound));
				if (refresh || !exactView) {
					const auto planes = Read<Planes>(reinterpret_cast<uintptr_t>(&livePlanes));
					const View key{ state.generation, state.frame, cullerToken, control, planes };
					if (!capture)
						capture.reset(new (std::nothrow) Request);
					if (capture && !capture->count)
						capture->view = key;
					if (capture && capture->count < RecordCapacity && capture->view.SameInputs(key)) {
						capture->samples[capture->count++] = { geometryToken, sphere };
						++current.stats.captured;
					} else {
						++current.stats.captureDrops;
					}
				}
				if (!certificate || !exactView)
					return false;
				++current.stats.candidates;
				const auto active = static_cast<uint32_t>(culler->planes.activePlanes.underlying());
				if (certificate->sphere != sphere || !certificate->Rejects(active, mxcsr))
					return false;
				++current.stats.exactRejects;
				if (!current.apply || state.mode.load(std::memory_order_relaxed) != Mode::Apply)
					return false;
				if (culler->updateAccumulateFlag)
					object->GetFlags().reset(RE::NiAVObject::Flag::kAccumulated);
				++current.stats.appliedRejects;
				return true;
			}

			static void thunk(Culler* culler, RE::NiAVObject* object, int32_t alphaGroup)
			{
				if (!scope || !Reject(culler, object, alphaGroup))
					func(culler, object, alphaGroup);
			}

			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	std::size_t ReserveCasterPlan() noexcept
	{
		return StartupMode() == Mode::Off ? 0 : RequiredTrampoline;
	}

	bool CasterPlanRequested() noexcept
	{
		const auto* installed = runtime.load(std::memory_order_acquire);
		return installed && installed->mode.load(std::memory_order_relaxed) != Mode::Off;
	}

	void InstallCasterPlan()
	{
		const auto startupMode = StartupMode();
		if (runtime.load(std::memory_order_relaxed) || startupMode == Mode::Off)
			return;
		if (SKSE::GetTrampoline().free_size() < RequiredTrampoline) {
			logger::warn("Shadow caster plan inactive because trampoline space is insufficient");
			return;
		}

		const auto base = REL::Module::get().base();
		const auto sco = reinterpret_cast<uintptr_t>(GetModuleHandleW(L"SkyrimCPUOptimizations.dll"));
		if (Read<std::array<uint8_t, 5>>(base + GatherCall) != NativeGather ||
			Read<std::array<uint8_t, 5>>(base + SphereCall) != NativeSphere || !OwnsSphere(base, sco)) {
			logger::warn("Shadow caster plan inactive because native site ownership differs");
			return;
		}
		std::unique_ptr<Runtime> state;
		try {
			state = std::make_unique<Runtime>();
			state->base = base;
			state->sco = sco;
			const REL::Relocation<uintptr_t> accumulatorTable{ RE::BSShaderAccumulator::VTABLE[0] };
			state->accumulatorTable = accumulatorTable.address();
			state->sphereOwner = Read<std::array<uint8_t, 5>>(base + SphereEntry);
		} catch (const std::bad_alloc&) {
			logger::warn("Shadow caster plan inactive because coordinator allocation failed");
			return;
		}
		auto* installed = state.release();
		runtime.store(installed, std::memory_order_release);
		stl::write_thunk_call<Sphere>(base + SphereCall);
		stl::write_thunk_call<Gather>(base + GatherCall);
		installed->status.store(startupMode == Mode::Apply ? "apply" : "observe", std::memory_order_relaxed);
		installed->mode.store(startupMode, std::memory_order_release);
		logger::info("Shadow caster plan {}", installed->status.load(std::memory_order_relaxed));
	}

	void ShutdownCasterPlan() noexcept
	{
		if (auto* installed = runtime.load(std::memory_order_acquire)) {
			installed->mode.store(Mode::Off, std::memory_order_release);
			installed->status.store("stopped", std::memory_order_relaxed);
			installed->Stop();
		}
	}

	void PublishCasterFrame(uint64_t frameSerial, uint64_t worldEpoch, bool eligible) noexcept
	{
		auto* installed = runtime.load(std::memory_order_acquire);
		if (!installed || installed->mode.load(std::memory_order_acquire) == Mode::Off)
			return;
		auto& state = *installed;
		const auto threadID = GetCurrentThreadId();
		if (!state.renderThread.load(std::memory_order_relaxed)) {
			if (!eligible)
				return;
			if (!Lifecycle::ClaimOwner()) {
				state.status.store("shutdown-owner", std::memory_order_relaxed);
				state.mode.store(Mode::Off, std::memory_order_release);
				return;
			}
			try {
				state.worker = std::thread([installed] { installed->Run(); });
			} catch (const std::system_error&) {
				state.status.store("worker-start-failed", std::memory_order_relaxed);
				state.mode.store(Mode::Off, std::memory_order_release);
				return;
			} catch (const std::bad_alloc&) {
				state.status.store("worker-start-failed", std::memory_order_relaxed);
				state.mode.store(Mode::Off, std::memory_order_release);
				return;
			}
			state.renderThread.store(threadID, std::memory_order_release);
		}
		if (state.renderThread.load(std::memory_order_acquire) != threadID) {
			state.status.store("render-thread-changed", std::memory_order_relaxed);
			state.mode.store(Mode::Off, std::memory_order_release);
			return;
		}

		const bool owns = OwnsSphere(state.base, state.sco) &&
			Read<std::array<uint8_t, 5>>(state.base + SphereEntry) == state.sphereOwner;
		const bool continuous = state.eligible && eligible && owns && worldEpoch == state.world &&
			frameSerial > state.frame;
		if (!owns) {
			state.ownershipLosses.fetch_add(1, std::memory_order_relaxed);
			state.status.store("ownership-lost", std::memory_order_relaxed);
			state.mode.store(Mode::Off, std::memory_order_release);
		}
		if (!continuous) {
			state.invalidations.fetch_add(1, std::memory_order_relaxed);
			++state.generation;
		}
		state.Rotate(continuous);
		state.world = worldEpoch;
		state.frame = frameSerial;
		state.eligible = eligible && owns && worldEpoch && frameSerial;
		if (state.eligible)
			state.frames.fetch_add(1, std::memory_order_relaxed);
	}

	CasterPlanStats SnapshotCasterPlan() noexcept
	{
		CasterPlanStats result{ "inactive" };
		if (const auto* installed = runtime.load(std::memory_order_acquire)) {
			const auto& state = *installed;
			result.status = state.status.load(std::memory_order_relaxed);
			result.frames = state.frames.load(std::memory_order_relaxed);
			result.invalidations = state.invalidations.load(std::memory_order_relaxed);
			result.ownershipLosses = state.ownershipLosses.load(std::memory_order_relaxed);
			for (std::size_t i = 0; i < result.lanes.size(); ++i)
				result.lanes[i] = state.lanes[i].stats.Snapshot();
		}
		return result;
	}
}
