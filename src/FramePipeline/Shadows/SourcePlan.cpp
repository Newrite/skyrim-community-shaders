#include "SourcePlan.h"
#include "SourcePlanCore.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <type_traits>
#include <utility>

namespace FramePipeline::Shadows
{
	namespace
	{
		using namespace SourceDetail;
		using Culler = RE::BSCullingProcess;
		using Context = Culler::CullingContext;
		using PlaneMask = decltype(RE::NiFrustumPlanes::activePlanes);

		static_assert(sizeof(PlaneMask) == sizeof(uint32_t) && std::is_trivially_copyable_v<PlaneMask>);
		static_assert(sizeof(RE::NiFrustumPlanes) == 0x70 && sizeof(RE::NiBound) == 0x10);
		constexpr uintptr_t WorkerSite = 0x12D6FA0;
		constexpr uintptr_t WorkerTarget = 0x12D6F20;
		constexpr uintptr_t OperatorSite = 0xD5A32A;
		constexpr uintptr_t OperatorTarget = 0xD5C3A0;
		constexpr uintptr_t SourceCount = 0x3233438;
		constexpr std::size_t TrampolineBytes = 2 * 14;
		constexpr uint64_t MinimumComparisons = 32;
		constexpr uint32_t MaxPlaneSets = 255;
		using Edge = std::array<uint8_t, 5>;

		enum class Mode : uint8_t { Off, Observe, Apply };

		struct Runtime
		{
			uintptr_t base{};
			uintptr_t cullerTable{};
			Edge workerBranch{}, opcodeCall{};
			std::atomic<Mode> mode{ Mode::Off };
			std::atomic_bool eligible{};
			std::atomic<const char*> status{ "inactive" };
			std::atomic_uint64_t jobs{}, incompatibleJobs{}, scopedCalls{}, graphMisses{}, radiusFallbacks{}, controlFallbacks{};
			std::atomic_uint64_t extendedGraphFallbacks{};
			std::atomic_uint64_t compared{}, mismatches{}, applied{}, ownershipLosses{};
			std::array<std::atomic_uint64_t, 7> populations{};
		};

		Runtime runtime;

		Mode StartupMode() noexcept
		{
			static const auto mode = []() noexcept {
				if (REL::Module::get().version() != SKSE::RUNTIME_SSE_1_5_97)
					return Mode::Off;
				try {
					std::error_code error;
					const bool observe = std::filesystem::exists("Data/SKSE/Plugins/CommunityShaders/ShadowSourcePlan.observe", error);
					if (error)
						return Mode::Off;
					const bool apply = std::filesystem::exists("Data/SKSE/Plugins/CommunityShaders/ShadowSourcePlan.enable", error);
					if (error || observe == apply)
						return Mode::Off;
					return apply ? Mode::Apply : Mode::Observe;
				} catch (...) {
					return Mode::Off;
				}
			}();
			return mode;
		}

		template <class T>
		T Read(uintptr_t address) noexcept
		{
			T value;
			std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(value));
			return value;
		}

		bool Exact(uintptr_t address, std::size_t length, uint64_t expected) noexcept
		{
			const auto* bytes = reinterpret_cast<const uint8_t*>(address);
			uint64_t hash = 14695981039346656037ULL;
			for (std::size_t i = 0; i < length; ++i)
				hash = (hash ^ bytes[i]) * 1099511628211ULL;
			return hash == expected;
		}

		bool ExactOwners(uintptr_t base) noexcept
		{
			return Exact(base + WorkerTarget, 0x65, 0x676E6EE72B93FE0FULL) &&
				Exact(base + OperatorTarget, 0x92, 0x12BD4ED551D9F447ULL) &&
				Read<uint32_t>(base + 0x152D050) == 0x80000000u &&
				Read<std::array<uint8_t, 7>>(base + 0x1324FE3) == std::array<uint8_t, 7>{ 0x48, 0x8D, 0x15, 0xB6, 0x1F, 0xFB, 0xFF } &&
				Read<Edge>(base + 0x1324FF1) == Edge{ 0xE8, 0x4A, 0xCD, 0x90, 0xFF } &&
				Read<Edge>(base + 0x1325009) == Edge{ 0xE8, 0x92, 0x1F, 0xFB, 0xFF };
		}

		bool OwnsRelay(uintptr_t site, const Edge& edge, uintptr_t target) noexcept
		{
			if (Read<Edge>(site) != edge)
				return false;
			const auto relay = site + 5 + Read<int32_t>(site + 1);
			return Read<std::array<uint8_t, 6>>(relay) == std::array<uint8_t, 6>{ 0xFF, 0x25 } &&
				Read<uintptr_t>(relay + 6) == target;
		}

		void Disable(const char* reason) noexcept
		{
			runtime.mode.store(Mode::Off, std::memory_order_release);
			runtime.eligible.store(false, std::memory_order_relaxed);
			runtime.status.store(reason, std::memory_order_relaxed);
		}

		struct Scope;
		thread_local Scope* current;
		thread_local uint32_t sampleSequence{};

		struct Scope
		{
			Culler* culler;
			Mode mode;
			Scope* previous;
			SourcePlanStats local{};

			Scope(Culler* owner, Mode selected) noexcept :
				culler(owner), mode(selected), previous(std::exchange(current, this)) {}

			~Scope()
			{
				current = previous;
				runtime.jobs.fetch_add(1, std::memory_order_relaxed);
				runtime.scopedCalls.fetch_add(local.scopedCalls, std::memory_order_relaxed);
				runtime.graphMisses.fetch_add(local.graphMisses, std::memory_order_relaxed);
				runtime.extendedGraphFallbacks.fetch_add(local.extendedGraphFallbacks, std::memory_order_relaxed);
				runtime.radiusFallbacks.fetch_add(local.radiusFallbacks, std::memory_order_relaxed);
				runtime.controlFallbacks.fetch_add(local.controlFallbacks, std::memory_order_relaxed);
				runtime.applied.fetch_add(local.applied, std::memory_order_relaxed);
				for (std::size_t i = 0; i < local.activePlanePopulations.size(); ++i)
					runtime.populations[i].fetch_add(local.activePlanePopulations[i], std::memory_order_relaxed);
			}
		};

		struct Worker
		{
			static void thunk(Context* context)
			{
				const auto mode = runtime.mode.load(std::memory_order_acquire);
				if (mode != Mode::Off && runtime.eligible.load(std::memory_order_acquire)) {
					const auto count = Read<uint32_t>(runtime.base + SourceCount);
					if (context && context->cullingProcess && context->camera && context->visibleSet &&
						context->unk58 >= 6 && context->unk58 - 6 < count && !context->useParabolicCulling &&
						Read<uintptr_t>(reinterpret_cast<uintptr_t>(context->cullingProcess)) == runtime.cullerTable) {
						Scope scope(static_cast<Culler*>(context->cullingProcess), mode);
						func(context);
						return;
					}
					runtime.incompatibleJobs.fetch_add(1, std::memory_order_relaxed);
				}

				auto* previous = std::exchange(current, nullptr);
				func(context);
				current = previous;
			}

			static inline REL::Relocation<decltype(thunk)> func;
		};

		bool OwnsPlanes(Scope& scope, const RE::BSCompoundFrustum* graph, const RE::NiFrustumPlanes* planes) noexcept
		{
			if (!graph || !planes || scope.culler->compoundFrustum != graph)
				return false;
			const auto count = graph->planes.size();
			const auto* data = graph->planes.data();
			if (count > MaxPlaneSets) {
				++scope.local.extendedGraphFallbacks;
				return false;
			}
			if (!count || !data)
				return false;
			const auto begin = reinterpret_cast<uintptr_t>(data);
			const auto selected = reinterpret_cast<uintptr_t>(planes);
			return selected >= begin && (selected - begin) % sizeof(RE::NiFrustumPlanes) == 0 &&
				(selected - begin) / sizeof(RE::NiFrustumPlanes) < (std::min)(count, graph->freePlane);
		}

		Plane ReadPlane(const RE::NiFrustumPlanes& planes, unsigned i) noexcept
		{
			const auto& p = planes.cullingPlanes[i];
			return { p.normal.x, p.normal.y, p.normal.z, p.constant };
		}

#if defined(_MSC_VER)
#pragma float_control(precise, on, push)
#pragma fenv_access(on)
#endif
		struct Operator
		{
			static bool thunk(RE::BSCompoundFrustum* graph, const RE::NiBound* bound, RE::NiFrustumPlanes* planes)
			{
				auto* scope = current;
				if (!scope || runtime.mode.load(std::memory_order_acquire) == Mode::Off)
					return func(graph, bound, planes);

				auto& stats = scope->local;
				++stats.scopedCalls;
				if (!bound || !OwnsPlanes(*scope, graph, planes)) {
					++stats.graphMisses;
					return func(graph, bound, planes);
				}
				if (!PositiveNormal(bound->radius)) {
					++stats.radiusFallbacks;
					return func(graph, bound, planes);
				}
				const auto csr = _mm_getcsr();
				if (!MaskedExceptions(csr)) {
					++stats.controlFallbacks;
					return func(graph, bound, planes);
				}
				const auto mask = std::bit_cast<uint32_t>(planes->activePlanes);
				++stats.activePlanePopulations[std::popcount(mask & NativePlaneMask)];
				const Sphere sphere{ bound->center.x, bound->center.y, bound->center.z, bound->radius };
				const auto read = [&](unsigned i) { return ReadPlane(*planes, i); };
				const auto total = runtime.compared.load(std::memory_order_relaxed);
				const bool audit = (sampleSequence++ & 63u) == 0 || total < MinimumComparisons;
				if (audit) {
					auto predictedMask = mask;
					const auto predicted = NonContained(sphere, mask, read, [&](uint32_t m) { predictedMask = m; });
					const auto predictedCsr = _mm_getcsr();
					_mm_setcsr(csr);
					const auto native = func(graph, bound, planes);
					const auto nativeCsr = _mm_getcsr();
					if (native != predicted || std::bit_cast<uint32_t>(planes->activePlanes) != predictedMask ||
						nativeCsr != predictedCsr) {
						runtime.mismatches.fetch_add(1, std::memory_order_relaxed);
						Disable("comparison-mismatch");
					} else {
						runtime.compared.fetch_add(1, std::memory_order_relaxed);
					}
					return native;
				}
				if (scope->mode != Mode::Apply || !runtime.eligible.load(std::memory_order_relaxed) ||
					runtime.mode.load(std::memory_order_relaxed) != Mode::Apply)
					return func(graph, bound, planes);

				const auto result = NonContained(sphere, mask, read, [&](uint32_t m) {
					planes->activePlanes = std::bit_cast<PlaneMask>(m);
					std::atomic_signal_fence(std::memory_order_seq_cst);
				});
				++stats.applied;
				return result;
			}

			static inline REL::Relocation<decltype(thunk)> func;
		};
#if defined(_MSC_VER)
#pragma fenv_access(off)
#pragma float_control(pop)
#endif
	}

	std::size_t ReserveSourcePlan() noexcept
	{
		return StartupMode() == Mode::Off ? 0 : TrampolineBytes;
	}

	bool SourcePlanRequested() noexcept
	{
		return runtime.mode.load(std::memory_order_relaxed) != Mode::Off;
	}

	void InstallSourcePlan()
	{
		const auto mode = StartupMode();
		if (mode == Mode::Off || runtime.base)
			return;
		auto& trampoline = SKSE::GetTrampoline();
		const auto base = REL::Module::get().base();
		if (trampoline.free_size() < TrampolineBytes ||
			Read<Edge>(base + WorkerSite) != Edge{ 0xE9, 0x7B, 0xFF, 0xFF, 0xFF } ||
			Read<Edge>(base + OperatorSite) != Edge{ 0xE8, 0x71, 0x20, 0x00, 0x00 } ||
			!ExactOwners(base)) {
			runtime.status.store("incompatible-installation", std::memory_order_relaxed);
			logger::warn("Shadow source plan inactive because code ownership or trampoline space differs");
			return;
		}
		runtime.base = base;
		const REL::Relocation<uintptr_t> cullerTable{ Culler::VTABLE[0] };
		runtime.cullerTable = cullerTable.address();
		Operator::func = base + OperatorTarget;
		Worker::func = base + WorkerTarget;
		(void)trampoline.write_call<5>(base + OperatorSite, Operator::thunk);
		(void)trampoline.write_branch<5>(base + WorkerSite, Worker::thunk);
		runtime.workerBranch = Read<Edge>(base + WorkerSite);
		runtime.opcodeCall = Read<Edge>(base + OperatorSite);
		runtime.status.store(mode == Mode::Apply ? "apply" : "observe", std::memory_order_relaxed);
		runtime.mode.store(mode, std::memory_order_release);
	}

	void PublishSourceFrame(bool eligible) noexcept
	{
		if (!SourcePlanRequested())
			return;
		if (eligible && (!OwnsRelay(runtime.base + WorkerSite, runtime.workerBranch, reinterpret_cast<uintptr_t>(&Worker::thunk)) ||
							!OwnsRelay(runtime.base + OperatorSite, runtime.opcodeCall, reinterpret_cast<uintptr_t>(&Operator::thunk)) ||
							!ExactOwners(runtime.base))) {
			runtime.ownershipLosses.fetch_add(1, std::memory_order_relaxed);
			Disable("ownership-lost");
			return;
		}
		runtime.eligible.store(eligible, std::memory_order_release);
	}

	SourcePlanStats SnapshotSourcePlan() noexcept
	{
		SourcePlanStats result;
		result.status = runtime.status.load(std::memory_order_relaxed);
		result.jobs = runtime.jobs.load(std::memory_order_relaxed);
		result.incompatibleJobs = runtime.incompatibleJobs.load(std::memory_order_relaxed);
		result.scopedCalls = runtime.scopedCalls.load(std::memory_order_relaxed);
		result.graphMisses = runtime.graphMisses.load(std::memory_order_relaxed);
		result.extendedGraphFallbacks = runtime.extendedGraphFallbacks.load(std::memory_order_relaxed);
		result.radiusFallbacks = runtime.radiusFallbacks.load(std::memory_order_relaxed);
		result.controlFallbacks = runtime.controlFallbacks.load(std::memory_order_relaxed);
		result.compared = runtime.compared.load(std::memory_order_relaxed);
		result.mismatches = runtime.mismatches.load(std::memory_order_relaxed);
		result.applied = runtime.applied.load(std::memory_order_relaxed);
		result.ownershipLosses = runtime.ownershipLosses.load(std::memory_order_relaxed);
		for (std::size_t i = 0; i < result.activePlanePopulations.size(); ++i)
			result.activePlanePopulations[i] = runtime.populations[i].load(std::memory_order_relaxed);
		return result;
	}
}
