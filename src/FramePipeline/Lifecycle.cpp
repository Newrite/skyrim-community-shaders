#include "Lifecycle.h"

#include <array>
#include <atomic>
#include <cstring>

namespace FramePipeline::Lifecycle
{
	namespace
	{
		using MainLoop = void (*)();

		constexpr std::uintptr_t kCallerContext = 0x5ACC00;
		constexpr std::uintptr_t kMainLoop = 0x5AF3D0;
		constexpr std::size_t kTrampolineBytes = 14;
		// The neighboring shutdown call is owned by other plugins on some profiles.
		// Wrap the still-native main loop. Its return precedes all shutdown handlers.
		constexpr std::array<std::uint8_t, 5> kCallerBytes{ 0xE8, 0xCB, 0x27, 0x00, 0x00 };
		constexpr std::array<std::uint8_t, 19> kLoopBytes{
			0x4C, 0x8B, 0xDC, 0x49, 0x89, 0x5B, 0x08, 0x49, 0x89, 0x73,
			0x10, 0x57, 0x48, 0x81, 0xEC, 0x80, 0x00, 0x00, 0x00
		};

		constinit std::atomic<State> disposition{ State::Disabled };
		constinit std::atomic<DWORD> owner{};
		constinit std::atomic<Callback> onShutdown{};
		constinit MainLoop original{};
		constinit std::atomic<DWORD> loopThread{};

		bool Supported() noexcept
		{
			return REL::Module::get().version() == SKSE::RUNTIME_SSE_1_5_97;
		}

		template <std::size_t N>
		bool Matches(std::uintptr_t base, std::uintptr_t rva, const std::array<std::uint8_t, N>& bytes) noexcept
		{
			const auto address = base + rva;
			const auto* code = reinterpret_cast<const void*>(address);
			MEMORY_BASIC_INFORMATION info{};
			if (!VirtualQuery(code, &info, sizeof(info)) || info.AllocationBase != reinterpret_cast<void*>(base) ||
				info.State != MEM_COMMIT || info.Type != MEM_IMAGE || (info.Protect & PAGE_GUARD))
				return false;
			const auto protection = info.Protect & 0xFF;
			if (protection != PAGE_EXECUTE_READ && protection != PAGE_EXECUTE_READWRITE && protection != PAGE_EXECUTE_WRITECOPY)
				return false;
			const auto remaining = info.RegionSize - (address - reinterpret_cast<std::uintptr_t>(info.BaseAddress));
			return remaining >= N && std::memcmp(code, bytes.data(), N) == 0;
		}

		constexpr State OwnerDisposition(DWORD expected, DWORD current) noexcept
		{
			if (expected == 0)
				return State::OwnerUnclaimed;
			return expected == current ? State::Called : State::OwnerMismatch;
		}

		static_assert(OwnerDisposition(0, 7) == State::OwnerUnclaimed);
		static_assert(OwnerDisposition(8, 7) == State::OwnerMismatch);
		static_assert(OwnerDisposition(7, 7) == State::Called);

		void MainLoopThunk()
		{
			loopThread.store(GetCurrentThreadId(), std::memory_order_release);
			logger::info("[FramePipeline] MainLoop owner {}", GetCurrentThreadId());
			original();
			loopThread.store(0, std::memory_order_release);
			if (const auto callback = onShutdown.exchange(nullptr, std::memory_order_acq_rel)) {
				const auto result = OwnerDisposition(owner.load(std::memory_order_acquire), GetCurrentThreadId());
				if (result == State::Called)
					callback();
				disposition.store(result, std::memory_order_release);
			}
			logger::info("[FramePipeline] MainLoop returned, worker disposition {}", static_cast<unsigned>(Status()));
		}
	}

	std::size_t Reserve() noexcept
	{
		return Supported() ? kTrampolineBytes : 0;
	}

	bool Install(Callback callback)
	{
		const auto status = Status();
		if (status != State::Disabled || !callback)
			return status == State::Installed && callback == onShutdown.load(std::memory_order_acquire);
		if (!Supported()) {
			disposition.store(State::UnsupportedRuntime, std::memory_order_release);
			return false;
		}
		const auto base = REL::Module::get().base();
		if (!Matches(base, kCallerContext, kCallerBytes) || !Matches(base, kMainLoop, kLoopBytes)) {
			disposition.store(State::UnexpectedCode, std::memory_order_release);
			return false;
		}
		auto& trampoline = SKSE::GetTrampoline();
		if (trampoline.free_size() < kTrampolineBytes) {
			disposition.store(State::TrampolineFull, std::memory_order_release);
			return false;
		}
		original = reinterpret_cast<MainLoop>(base + kMainLoop);
		onShutdown.store(callback, std::memory_order_release);
		(void)trampoline.write_call<5>(base + kCallerContext, MainLoopThunk);
		disposition.store(State::Installed, std::memory_order_release);
		return true;
	}

	bool ClaimOwner() noexcept
	{
		if (Status() != State::Installed || loopThread.load(std::memory_order_acquire) != GetCurrentThreadId())
			return false;
		const auto tid = GetCurrentThreadId();
		DWORD previous{};
		return owner.compare_exchange_strong(previous, tid, std::memory_order_acq_rel) || previous == tid;
	}

	State Status() noexcept
	{
		return disposition.load(std::memory_order_acquire);
	}
}
