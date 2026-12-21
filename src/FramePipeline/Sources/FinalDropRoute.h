#pragma once

#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstring>
#include <limits>

namespace FramePipeline::Sources::Detail
{
	class FinalDropRoute
	{
	public:
		using Free = void (*)(void*, std::uint32_t);
		enum class Result { Installed, Unavailable, Unsafe };
		static constexpr std::size_t StubBytes = 14;
		static constexpr std::uintptr_t TailWord = 0xD6C380;
		static constexpr std::uintptr_t FreeEntry = 0x134A498;
		static_assert(TailWord % sizeof(LONG64) == 0);

		[[nodiscard]] Free Forward() const noexcept { return forward_.load(std::memory_order_acquire); }
		[[nodiscard]] bool Active() const noexcept { return armed_.load(std::memory_order_acquire); }
		[[nodiscard]] bool Lost() const noexcept { return lost_.load(std::memory_order_acquire); }
		[[nodiscard]] bool UsesEngineFixesTbb() const noexcept { return Active() && engine_ != 0; }

		[[nodiscard]] bool Intact() const noexcept
		{
			if (!Active() || lost_.load(std::memory_order_acquire))
				return false;
			if (InstalledBytes())
				return true;
			lost_.store(true, std::memory_order_release);
			return false;
		}

		// Startup, before the stock source writer can publish its live registry.
		[[nodiscard]] Result Install(std::uintptr_t image, Free callback) noexcept
		{
			image_ = image;
			if (!CapturePinned())
				return Result::Unavailable;
			auto& trampoline = SKSE::GetTrampoline();
			if (trampoline.free_size() < StubBytes)
				return Result::Unavailable;
			stub_ = reinterpret_cast<std::uintptr_t>(trampoline.allocate(StubBytes));
			if (!stub_)
				return Result::Unavailable;
			const auto afterJump = image_ + TailWord + 6;
			const auto delta = static_cast<std::int64_t>(stub_) - static_cast<std::int64_t>(afterJump);
			if (delta < (std::numeric_limits<std::int32_t>::min)() || delta > (std::numeric_limits<std::int32_t>::max)())
				return Result::Unavailable;

			// A leaf trampoline preserves the caller stack and both allocator arguments.
			stubBytes_ = { 0xFF, 0x25, 0, 0, 0, 0 };
			const auto address = reinterpret_cast<std::uintptr_t>(callback);
			std::memcpy(stubBytes_.data() + 6, &address, sizeof(address));
			std::memcpy(reinterpret_cast<void*>(stub_), stubBytes_.data(), stubBytes_.size());
			if (!::FlushInstructionCache(::GetCurrentProcess(), reinterpret_cast<void*>(stub_), stubBytes_.size()))
				return Result::Unavailable;
			auto branch = StockWord;
			const auto relative = static_cast<std::int32_t>(delta);
			std::memcpy(branch.data() + 2, &relative, sizeof(relative));
			newWord_ = std::bit_cast<LONG64>(branch);
			forward_.store(reinterpret_cast<Free>(image_ + FreeEntry), std::memory_order_release);

			auto* location = reinterpret_cast<volatile LONG64*>(image_ + TailWord);
			auto* page = reinterpret_cast<void*>(image_ + TailWord);
			DWORD oldProtect{};
			if (!::VirtualProtect(page, sizeof(LONG64), PAGE_EXECUTE_READWRITE, &oldProtect))
				return Result::Unavailable;
			if (oldProtect != PAGE_EXECUTE_READ) {
				DWORD ignored{};
				return ::VirtualProtect(page, sizeof(LONG64), oldProtect, &ignored) ? Result::Unavailable : Result::Unsafe;
			}
			const auto expected = std::bit_cast<LONG64>(StockWord);
			const bool replaced = ::InterlockedCompareExchange64(location, newWord_, expected) == expected;
			const bool visible = replaced && ::FlushInstructionCache(::GetCurrentProcess(), page, sizeof(LONG64));
			if (visible && InstalledBytes()) {
				DWORD ignored{};
				if (::VirtualProtect(page, sizeof(LONG64), oldProtect, &ignored)) {
					armed_.store(true, std::memory_order_release);
					return Result::Installed;
				}
			}

			// Restore only bytes we own. A competing writer's word is never overwritten.
			DWORD rollbackProtect{};
			const bool writable = replaced && ::VirtualProtect(page, sizeof(LONG64), PAGE_EXECUTE_READWRITE, &rollbackProtect);
			const auto observed = writable ? ::InterlockedCompareExchange64(location, expected, newWord_) : 0;
			const bool restored = writable && (observed == newWord_ || observed == expected) &&
			                      ::FlushInstructionCache(::GetCurrentProcess(), page, sizeof(LONG64));
			DWORD ignored{};
			const bool protectedAgain = ::VirtualProtect(page, sizeof(LONG64), oldProtect, &ignored) != FALSE;
			return restored && protectedAgain && Same(image_ + TailWord, StockWord) ?
			       Result::Unavailable : Result::Unsafe;
		}

	private:
		static constexpr std::uintptr_t Drop = 0xD6C320;
		static constexpr std::uintptr_t FreeBody = 0x102570;
		static constexpr std::uintptr_t HeapBody = 0xC02560;
		static constexpr std::array<std::uint8_t, 8> StockWord{ 0x5B, 0xE9, 0x12, 0xE1, 0x5D, 0x00, 0x48, 0x83 };
		static constexpr std::array<std::uint8_t, 5> StockFreeEntry{ 0xE9, 0xD3, 0x80, 0xDB, 0xFE };
		// EngineFixes.dll 7.0.20.0, audited PDB and PE. The SE MemoryManager
		// veneer passes unaligned deallocation through this exact TBB implementation.
		static constexpr std::uintptr_t EngineDeallocate = 0x6EFA0;
		static constexpr std::uintptr_t EngineAllocator = 0x2695A0;
		static constexpr std::uintptr_t TbbVtable = 0x1EB530;
		static constexpr std::uintptr_t TbbDeallocate = 0x6E430;
		static constexpr std::uintptr_t ScalableFree = 0xF13D0;

		template <std::size_t N>
		[[nodiscard]] static std::uint64_t Hash(const std::array<std::uint8_t, N>& bytes) noexcept
		{
			std::uint64_t hash = 0xCBF29CE484222325ull;
			for (const auto byte : bytes)
				hash = (hash ^ byte) * 0x100000001B3ull;
			return hash;
		}

		template <std::size_t N>
		[[nodiscard]] static bool Same(std::uintptr_t ptr, const std::array<std::uint8_t, N>& bytes) noexcept
		{
			return std::memcmp(reinterpret_cast<const void*>(ptr), bytes.data(), bytes.size()) == 0;
		}

		[[nodiscard]] static bool Readable(std::uintptr_t address, std::size_t size, std::uintptr_t module = 0) noexcept
		{
			MEMORY_BASIC_INFORMATION info{};
			if (!address || !::VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info)) ||
				info.State != MEM_COMMIT || (info.Protect & (PAGE_GUARD | PAGE_NOACCESS)) ||
				(module && (info.Type != MEM_IMAGE || reinterpret_cast<std::uintptr_t>(info.AllocationBase) != module)))
				return false;
			const auto offset = address - reinterpret_cast<std::uintptr_t>(info.BaseAddress);
			return offset <= info.RegionSize && size <= info.RegionSize - offset;
		}

		[[nodiscard]] bool CaptureEngineFixes() noexcept
		{
			constexpr std::array<std::uint8_t, 6> veneer{ 0xFF, 0x25, 0, 0, 0, 0 };
			if (std::memcmp(heap_.data(), veneer.data(), veneer.size()) != 0)
				return false;
			for (std::size_t i = StubBytes; i < heap_.size(); ++i)
				if (heap_[i] != 0xCC)
					return false;
			std::uintptr_t target{};
			std::memcpy(&target, heap_.data() + veneer.size(), sizeof(target));
			const auto base = reinterpret_cast<std::uintptr_t>(::GetModuleHandleW(L"EngineFixes.dll"));
			if (!base || target != base + EngineDeallocate || !Readable(target, engineFree_.size(), base) ||
				!Readable(base + TbbDeallocate, tbbFree_.size(), base) || !Readable(base + ScalableFree, scalableFree_.size(), base) ||
				!Readable(base + EngineAllocator, sizeof(std::uintptr_t), base) ||
				!Readable(base + TbbVtable + 0x30, sizeof(std::uintptr_t), base))
				return false;
			std::memcpy(engineFree_.data(), reinterpret_cast<const void*>(target), engineFree_.size());
			std::memcpy(tbbFree_.data(), reinterpret_cast<const void*>(base + TbbDeallocate), tbbFree_.size());
			std::memcpy(scalableFree_.data(), reinterpret_cast<const void*>(base + ScalableFree), scalableFree_.size());
			const auto object = *reinterpret_cast<const std::uintptr_t*>(base + EngineAllocator);
			if (!Readable(object, sizeof(std::uintptr_t)) || *reinterpret_cast<const std::uintptr_t*>(object) != base + TbbVtable ||
				*reinterpret_cast<const std::uintptr_t*>(base + TbbVtable + 0x30) != base + TbbDeallocate ||
				Hash(engineFree_) != 0xCE0D946CBA1B9C76ull || Hash(tbbFree_) != 0xC64C26B32797036Cull ||
				Hash(scalableFree_) != 0x6C426374A40FA299ull)
				return false;
			// SKSE keeps the plugin loaded. Take an explicit process-lifetime
			// module reference for the stored code and allocator identity.
			HMODULE owner{};
			if (!::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(target), &owner))
				return false;
			if (reinterpret_cast<std::uintptr_t>(owner) != base) {
				::FreeLibrary(owner);
				return false;
			}
			engine_ = base;
			tbbObject_ = object;
			return true;
		}

		[[nodiscard]] bool EngineFixesIntact() const noexcept
		{
			return !engine_ || (*reinterpret_cast<const std::uintptr_t*>(engine_ + EngineAllocator) == tbbObject_ &&
			       *reinterpret_cast<const std::uintptr_t*>(tbbObject_) == engine_ + TbbVtable &&
			       *reinterpret_cast<const std::uintptr_t*>(engine_ + TbbVtable + 0x30) == engine_ + TbbDeallocate &&
			       Same(engine_ + EngineDeallocate, engineFree_) && Same(engine_ + TbbDeallocate, tbbFree_) &&
			       Same(engine_ + ScalableFree, scalableFree_));
		}

		[[nodiscard]] bool CapturePinned() noexcept
		{
			std::memcpy(prefix_.data(), reinterpret_cast<const void*>(image_ + Drop), prefix_.size());
			std::memcpy(suffix_.data(), reinterpret_cast<const void*>(image_ + TailWord + 8), suffix_.size());
			std::memcpy(free_.data(), reinterpret_cast<const void*>(image_ + FreeBody), free_.size());
			std::memcpy(heap_.data(), reinterpret_cast<const void*>(image_ + HeapBody), heap_.size());
			return Hash(prefix_) == 0xF2BFD398114107D1ull && Hash(suffix_) == 0xDDAF819F89A44E0Full &&
			       Hash(free_) == 0x152372B3E17EAB39ull && Same(image_ + TailWord, StockWord) &&
			       Same(image_ + FreeEntry, StockFreeEntry) &&
			       (Hash(heap_) == 0xFBE3A7786778B820ull || CaptureEngineFixes());
		}

		[[nodiscard]] bool InstalledBytes() const noexcept
		{
			return Same(image_ + TailWord, std::bit_cast<std::array<std::uint8_t, 8>>(newWord_)) &&
			       Same(stub_, stubBytes_) && Same(image_ + Drop, prefix_) && Same(image_ + TailWord + 8, suffix_) &&
			       Same(image_ + FreeEntry, StockFreeEntry) && Same(image_ + FreeBody, free_) &&
			       Same(image_ + HeapBody, heap_) && EngineFixesIntact();
		}

		std::uintptr_t image_{}, stub_{};
		std::uintptr_t engine_{}, tbbObject_{};
		LONG64 newWord_{};
		std::array<std::uint8_t, StubBytes> stubBytes_{};
		std::array<std::uint8_t, 96> prefix_{};
		std::array<std::uint8_t, 4> suffix_{};
		std::array<std::uint8_t, 70> free_{};
		std::array<std::uint8_t, 276> heap_{};
		std::array<std::uint8_t, 33> engineFree_{};
		std::array<std::uint8_t, 8> tbbFree_{};
		std::array<std::uint8_t, 147> scalableFree_{};
		std::atomic<Free> forward_{};
		std::atomic_bool armed_{};
		mutable std::atomic_bool lost_{};
	};
}
