#include "OrdinaryFast.h"

#include "OrdinaryFastCode.h"

#include <algorithm>
#include <array>
#include <filesystem>
#include <limits>
#include <span>

namespace FramePipeline::Owners::OrdinaryFast
{
	namespace
	{
		using Address = std::uintptr_t;
		constexpr Address kCaller = 0x13088C0;
		constexpr Address kCallerEnd = 0x130895C;
		constexpr Address kPreludeCall = 0x130892A;
		constexpr Address kPrelude = 0x1309F80;
		constexpr Address kSelectorCall = 0x1308932;
		constexpr Address kSelector = 0x1307160;
		constexpr Address kEmitter = 0xD6BFE0;
		constexpr Address kRenderer = 0x3028490;
		constexpr std::array<std::uint8_t, 5> kPreludeBytes{ 0xE8, 0x51, 0x16, 0, 0 };
		constexpr std::array<std::uint8_t, 5> kSelectorBytes{ 0xE8, 0x29, 0xE8, 0xFF, 0xFF };

		constexpr auto kPreludeMarker = L"Data/SKSE/Plugins/CommunityShaders/FramePipelineOrdinarySetup.enable";
		constexpr auto kSelectorMarker = L"Data/SKSE/Plugins/CommunityShaders/FramePipelineTriShapeDispatch.enable";
		constexpr auto kConflict = L"Data/SKSE/Plugins/CommunityShaders/RigidLighting.observe";

		Address preludeEntry{}, selectorEntry{};

		bool Marker(const wchar_t* name) noexcept try
		{
			std::error_code error;
			return std::filesystem::is_regular_file(name, error);
		} catch (...) {
			return false;
		}

		bool Supported() noexcept
		{
			return REL::Module::get().version() == SKSE::RUNTIME_SSE_1_5_97;
		}

		template <std::size_t N>
		bool Read(Address at, std::array<std::uint8_t, N>& bytes) noexcept
		{
			SIZE_T copied{};
			return at && ::ReadProcessMemory(::GetCurrentProcess(), reinterpret_cast<const void*>(at),
			           bytes.data(), bytes.size(), &copied) && copied == bytes.size();
		}

		std::uint64_t Hash(std::span<const std::uint8_t> bytes) noexcept
		{
			std::uint64_t hash = 14695981039346656037ull;
			for (const auto value : bytes)
				hash = (hash ^ value) * 1099511628211ull;
			return hash;
		}

		template <Address A, Address B>
		bool Matches(Address image, std::uint64_t expected) noexcept
		{
			std::array<std::uint8_t, B - A> bytes{};
			return Read(image + A, bytes) && Hash(bytes) == expected;
		}

		Address CallTarget(Address at) noexcept
		{
			std::array<std::uint8_t, 5> bytes{};
			std::int32_t displacement{};
			if (!Read(at, bytes) || bytes.front() != 0xE8)
				return 0;
			std::memcpy(&displacement, bytes.data() + 1, sizeof(displacement));
			return at + bytes.size() + displacement;
		}

		template <std::size_t N>
		bool Current(Address edge, Address stock, Address known, const std::array<std::uint8_t, N>& expected) noexcept
		{
			const auto route = CallTarget(edge);
			if (!known)
				return route == stock;
			std::array<std::uint8_t, N> bytes{};
			return route == known && Read(known, bytes) && bytes == expected;
		}

		template <std::size_t N>
		Address InstallEdge(Address edge, const std::array<std::uint8_t, N>& bytes,
			const std::array<std::uint8_t, 5>& expected)
		{
			auto& trampoline = SKSE::GetTrampoline();
			if (trampoline.free_size() < N)
				return 0;
			auto* code = trampoline.allocate(N);
			const auto entry = reinterpret_cast<Address>(code);
			const auto distance = static_cast<std::int64_t>(entry) - static_cast<std::int64_t>(edge + expected.size());
			if (distance < (std::numeric_limits<std::int32_t>::min)() ||
			    distance > (std::numeric_limits<std::int32_t>::max)())
				return 0;
			const auto displacement = static_cast<std::int32_t>(distance);
			std::array<std::uint8_t, 5> call{ 0xE8 };
			std::memcpy(call.data() + 1, &displacement, sizeof(displacement));
			std::memcpy(code, bytes.data(), N);
			if (!::FlushInstructionCache(::GetCurrentProcess(), code, N))
				return 0;
			return REL::safe_write(edge, call.data(), call.size(), expected) ? entry : 0;
		}
	}

	std::size_t Reserve() noexcept
	{
		if (!Supported() || Marker(kConflict))
			return 0;
		return (Marker(kPreludeMarker) ? sizeof(OrdinaryFastCode::Alpha) : 0) +
		       (Marker(kSelectorMarker) ? sizeof(OrdinaryFastCode::TriShape) : 0);
	}

	bool Intact() noexcept
	{
		if (!Supported())
			return false;
		const auto image = REL::Module::get().base();
		std::array<std::uint8_t, kCallerEnd - kCaller> caller{};
		if (!Read(image + kCaller, caller))
			return false;
		std::fill_n(caller.begin() + kPreludeCall - kCaller + 1, 4, 0);
		std::fill_n(caller.begin() + kSelectorCall - kCaller + 1, 4, 0);
		return Hash(caller) == 0x6CB63B8842F1AC24ull &&
		       Current(image + kPreludeCall, image + kPrelude, preludeEntry, OrdinaryFastCode::AlphaCode(image + kPrelude)) &&
		       Current(image + kSelectorCall, image + kSelector, selectorEntry,
		           OrdinaryFastCode::TriShapeCode(image + kRenderer, image + kEmitter, image + kSelector)) &&
		       Matches<kPrelude, 0x130A024>(image, 0x495C86A5C7A8B979ull) &&
		       (!selectorEntry || (Matches<kSelector, 0x130791C>(image, 0xD268327295B506E6ull) &&
		                           Matches<kEmitter, 0xD6C0CD>(image, 0x825FEE5F0DACB6DEull)));
	}

	void Install()
	{
		if (!Reserve() || !Intact())
			return;
		const auto image = REL::Module::get().base();
		if (!preludeEntry && Marker(kPreludeMarker))
			preludeEntry = InstallEdge(image + kPreludeCall, OrdinaryFastCode::AlphaCode(image + kPrelude), kPreludeBytes);
		if (!selectorEntry && Marker(kSelectorMarker) &&
		    Matches<kSelector, 0x130791C>(image, 0xD268327295B506E6ull) &&
		    Matches<kEmitter, 0xD6C0CD>(image, 0x825FEE5F0DACB6DEull)) {
			selectorEntry = InstallEdge(image + kSelectorCall,
			    OrdinaryFastCode::TriShapeCode(image + kRenderer, image + kEmitter, image + kSelector), kSelectorBytes);
		}
		if (preludeEntry || selectorEntry)
			logger::info("[OrdinaryFast] alphaPrelude={} type3Selector={} intact={}", bool(preludeEntry), bool(selectorEntry), Intact());
	}
}
