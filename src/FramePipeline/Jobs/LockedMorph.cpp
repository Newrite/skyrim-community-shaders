#include "LockedMorph.h"

#include "LockedMorphCopy.h"
#include "RE/B/BSDynamicTriShape.h"
#include "RE/S/ScrapHeap.h"
#include "Utils/VersionedRelocation.h"

#include <array>
#include <atomic>
#include <bit>
#include <filesystem>
#include <intrin.h>

namespace FramePipeline::Jobs::Morph
{
	namespace
	{
		using Allocate = void* (*)(RE::ScrapHeap*, std::size_t, std::size_t);
		using Publish = std::uintptr_t (*)(RE::BSDynamicTriShape*, const void*, bool);
		constexpr std::uintptr_t kAllocCall = 0x3D64FC, kAlloc = 0xC034A0;
		constexpr std::uintptr_t kCopyCall = 0x3D687D, kCopy = 0xC724D0;
		constexpr std::uintptr_t kProviderRoot = 0x30136C0, kProviderVtable = 0x186BF80, kProviderCopy = 0x1328160;
		constexpr std::uintptr_t kLockOwner = 0x168, kLockDepth = 0x16C;
		constexpr std::size_t kTrampoline = 2 * 14;
		constexpr std::uint32_t kBudget = 1024;
		constexpr auto kObserveMarker = LR"(Data\SKSE\Plugins\CommunityShaders\LockedMorph.observe)";
		constexpr auto kFastMarker = LR"(Data\SKSE\Plugins\CommunityShaders\LockedMorph.fast)";

		enum class Request : std::uint8_t { Off, Observe, Fast, Conflict };

		struct Counters
		{
			std::atomic<std::uint32_t> allocated{}, qualified{}, applied{}, readerUnavailable{};
			std::array<std::atomic<std::uint32_t>, 7> denial{};
			std::atomic<std::uint32_t> owner{};
		};

		constinit std::atomic<const char*> status{ "unrequested" };
		constinit std::atomic<std::uint32_t> remaining{};
		constinit std::atomic_bool installed{};
		constinit Counters counters{};
		thread_local Scratch captured;
		std::uintptr_t image{}, shapeVtable{};
		std::array<std::uintptr_t, 2> relays{}, thunks{};
		Allocate nativeAlloc{};
		Publish nativeCopy{};
		ReaderAuthority readerAuthority{};

		Request Mode() noexcept
		{
			static const auto mode = []() noexcept {
				try {
					std::error_code ec;
					const bool observe = std::filesystem::exists(kObserveMarker, ec);
					if (ec)
						return Request::Off;
					const bool fast = std::filesystem::exists(kFastMarker, ec);
					if (ec)
						return Request::Off;
					if (observe && fast)
						return Request::Conflict;
					return fast ? Request::Fast : (observe ? Request::Observe : Request::Off);
				} catch (...) {
					return Request::Off;
				}
			}();
			return mode;
		}

		bool Capacity() noexcept
		{
			auto left = remaining.load(std::memory_order_relaxed);
			// A diagnostic receipt should not compete indefinitely with other workers.
			for (unsigned i = 0; left && i < 4; ++i) {
				if (remaining.compare_exchange_weak(left, left - 1, std::memory_order_relaxed))
					return true;
			}
			return false;
		}

		bool At(std::uintptr_t rva, std::size_t size, std::uint64_t expected) noexcept
		{
			const auto text = REL::Module::get().segment(REL::Segment::textx);
			const auto address = image + rva;
			if (address < text.address() || size > text.size() || address - text.address() > text.size() - size)
				return false;
			const auto* bytes = reinterpret_cast<const std::uint8_t*>(address);
			auto hash = 14695981039346656037ull;
			for (std::size_t i = 0; i < size; ++i)
				hash = (hash ^ bytes[i]) * 1099511628211ull;
			return hash == expected;
		}

		bool KnownBodies() noexcept
		{
			return At(0x3D6410, 0x4C2, 0xC60776A7FB5CBF89ull) &&
				At(kCopy, 0x10B, 0xD4F6859F48863663ull) &&
				At(kProviderCopy, 0x37, 0x02F9301329EE16FDull) &&
				At(0xD78C50, 0x11C, 0x0E30FCFED8659A57ull) &&
				At(0xC723C0, 0x24, 0xD65AC7ADB8B3D006ull) &&
				At(0xC72420, 0x4E, 0x8248DC9234BCA4B2ull) &&
				At(kAlloc, 0x12, 0xE864344FA0E28393ull) &&
				At(0xD78140, 0x20, 0xE84A4747774BD815ull);
		}

		bool Intact() noexcept
		{
			constexpr std::array calls{ kAllocCall, kCopyCall };
			for (std::size_t i = 0; i < relays.size(); ++i) {
				const auto relay = relays[i];
				if (!relay || !Util::VersionedRelocation::IsCallTo(image + calls[i], relay) ||
					!REL::verify_code(relay, REL::make_pattern<"FF 25 00 00 00 00">()))
					return false;
				std::uintptr_t current{};
				std::memcpy(&current, reinterpret_cast<const void*>(relay + 6), sizeof(current));
				if (current != thunks[i])
					return false;
			}
			const auto* provider = *reinterpret_cast<const std::uintptr_t* const*>(image + kProviderRoot);
			return provider && *provider == image + kProviderVtable &&
				*reinterpret_cast<const std::uintptr_t*>(image + kProviderVtable + 0x78) == image + kProviderCopy &&
				REL::verify_code(image + kCopy, REL::make_pattern<"48 89 5C 24 08 48 89 6C 24 10">()) &&
				REL::verify_code(image + kProviderCopy, REL::make_pattern<"40 53 48 83 EC 30">()) &&
				REL::verify_code(image + 0xD78C50, REL::make_pattern<"48 89 5C 24 18 48 89 6C 24 20">());
		}

		void* AllocThunk(RE::ScrapHeap* allocator, std::size_t bytes, std::size_t align)
		{
			const auto* slot = _AddressOfReturnAddress();
			void* data = nativeAlloc(allocator, bytes, align);
			captured = {};
			if (!installed.load(std::memory_order_acquire) || !remaining.load(std::memory_order_relaxed))
				return data;
			const auto candidate = Scratch::From(data, slot, bytes, align);
			if (candidate.source && Capacity()) {
				captured = candidate;
				counters.allocated.fetch_add(1, std::memory_order_relaxed);
			}
			return data;
		}

		std::uintptr_t CopyThunk(RE::BSDynamicTriShape* shape, const void* source, bool updateBounds)
		{
			const bool hadReceipt = captured.source != nullptr;
			const auto receipt = captured.Take(source, _AddressOfReturnAddress());
			if (!hadReceipt)
				return nativeCopy(shape, source, updateBounds);
			if (!receipt.source) {
				counters.denial[static_cast<std::size_t>(Reason::NoScratch)].fetch_add(1, std::memory_order_relaxed);
				return nativeCopy(shape, source, updateBounds);
			}
			if (!shape || updateBounds || *reinterpret_cast<const std::uintptr_t*>(shape) != shapeVtable ||
				shape->GetType().get() != RE::BSGeometry::Type::kDynamicTriShape || !Intact()) {
				counters.owner.fetch_add(1, std::memory_order_relaxed);
				return nativeCopy(shape, source, updateBounds);
			}

			const auto& dynamic = shape->GetDynamicTrishapeRuntimeData();
			const auto* shapeBytes = reinterpret_cast<const std::byte*>(shape);
			const auto lockOwner = *reinterpret_cast<const volatile std::uint32_t*>(shapeBytes + kLockOwner);
			const auto lockDepth = *reinterpret_cast<const volatile std::uint32_t*>(shapeBytes + kLockDepth);
			const auto tid = GetCurrentThreadId();
			const auto currentShape = shape->GetTrishapeRuntimeData().vertexCount;
			const auto& geometry = shape->GetGeometryRuntimeData();
			const auto desc = std::bit_cast<std::uint64_t>(geometry.vertexDesc);
			const auto stride = static_cast<std::uint32_t>((desc >> 2) & 0x3Cu);
			Copy operation;
			const auto reason = Admit(receipt, static_cast<std::byte*>(dynamic.dynamicData),
				dynamic.dataSize, currentShape, stride, tid, lockOwner, lockDepth, operation);
			if (reason != Reason::Ready) {
				counters.denial[static_cast<std::size_t>(reason)].fetch_add(1, std::memory_order_relaxed);
				return nativeCopy(shape, source, updateBounds);
			}
			counters.qualified.fetch_add(1, std::memory_order_relaxed);
			if (Mode() != Request::Fast)
				return nativeCopy(shape, source, updateBounds);
			if (!readerAuthority || !readerAuthority(shape) ||
				*reinterpret_cast<const volatile std::uint32_t*>(shapeBytes + kLockOwner) != tid ||
				*reinterpret_cast<const volatile std::uint32_t*>(shapeBytes + kLockDepth) != 1 ||
				dynamic.dynamicData != operation.destination || dynamic.dataSize < std::size_t{ currentShape } * kDestinationStride ||
				shape->GetTrishapeRuntimeData().vertexCount != currentShape ||
				std::bit_cast<std::uint64_t>(geometry.vertexDesc) != desc) {
				counters.readerUnavailable.fetch_add(1, std::memory_order_relaxed);
				return nativeCopy(shape, source, updateBounds);
			}

			Execute(operation);
			counters.applied.fetch_add(1, std::memory_order_relaxed);
			// The guarded native caller overwrites RCX for Unlock and never reads RAX.
			return 0;
		}
	}

	bool Requested() noexcept
	{
		return Mode() != Request::Off;
	}

	std::size_t Reserve() noexcept
	{
		const auto mode = Mode();
		return (mode == Request::Observe || mode == Request::Fast) &&
			REL::Module::get().version() == SKSE::RUNTIME_SSE_1_5_97 ? kTrampoline : 0;
	}

	bool Install(ReaderAuthority readers) noexcept try
	{
		const auto mode = Mode();
		if (mode == Request::Off)
			return false;
		if (mode == Request::Conflict) {
			status.store("conflicting-markers");
			return false;
		}
		if (installed.load(std::memory_order_acquire))
			return Intact();
		if (REL::Module::get().version() != SKSE::RUNTIME_SSE_1_5_97) {
			status.store("runtime");
			return false;
		}
		image = REL::Module::get().base();
		if (!KnownBodies()) {
			status.store("native-owner");
			return false;
		}
		auto& trampoline = SKSE::GetTrampoline();
		if (trampoline.free_size() < kTrampoline) {
			status.store("trampoline-full");
			return false;
		}
		shapeVtable = REL::Relocation<std::uintptr_t>{ RE::VTABLE_BSDynamicTriShape[0] }.address();
		nativeAlloc = reinterpret_cast<Allocate>(image + kAlloc);
		nativeCopy = reinterpret_cast<Publish>(image + kCopy);
		readerAuthority = readers;
		(void)trampoline.write_call<5>(image + kAllocCall, AllocThunk);
		(void)trampoline.write_call<5>(image + kCopyCall, CopyThunk);
		relays = { Util::VersionedRelocation::GetCallTarget(image + kAllocCall),
			Util::VersionedRelocation::GetCallTarget(image + kCopyCall) };
		thunks = { reinterpret_cast<std::uintptr_t>(&AllocThunk), reinterpret_cast<std::uintptr_t>(&CopyThunk) };
		remaining.store(kBudget, std::memory_order_relaxed);
		status.store(mode == Request::Fast ? (readers ? "guarded-fast" : "observe-no-reader-authority") : "observe");
		installed.store(true, std::memory_order_release);
		return true;
	} catch (...) {
		status.store("installation-failed");
		return false;
	}

	Status GetStatus() noexcept
	{
		const auto reason = [](Reason key) { return counters.denial[static_cast<std::size_t>(key)].load(); };
		return { status.load(), remaining.load(), counters.allocated.load(), counters.qualified.load(),
			counters.applied.load(), counters.readerUnavailable.load(), reason(Reason::NoScratch), reason(Reason::Count),
			reason(Reason::Stride), reason(Reason::Destination), reason(Reason::Alias), reason(Reason::Unlocked),
			counters.owner.load() };
	}
}
