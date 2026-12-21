#pragma once

#include "Pack.h"
#include "WriteWindow.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace WorldPack
{
	enum class Mode : std::uint8_t
	{
		Stock,
		Check,
		Fast
	};

	namespace Detail
	{
		inline constexpr std::array<std::uint32_t, 5> calls{ 0x12F2D5B, 0x12F2DC1, 0x12F2E1B, 0x12F2E79, 0x12F2EDF };
		inline constexpr std::array<std::uint32_t, 5> selectors{ 0, 0, 1, 0, 1 };
		constexpr std::uint64_t warmup = 512;
		constexpr std::uint64_t interval = 2048;
		constexpr std::size_t words = 12;

		enum Outcome : std::size_t
		{
			Stock,
			OutsideWorld,
			WrongGroup,
			MissingMap,
			Aliased,
			InvalidWindow,
			RejectedFP,
			Verified,
			Applied,
			Mismatch,
			Count
		};
		inline constexpr std::array labels{ "stock", "outsideWorld", "wrongGroup", "missingMap", "aliased", "invalidWindow", "rejectedFP", "verified", "applied", "mismatch" };
		static_assert(labels.size() == Count && calls.size() == selectors.size());

		struct Site
		{
			std::array<std::uint64_t, Count> counts{};
			std::uint64_t candidates{};
		};

		// Native reads the selector through the current VS, even on a validation call.
		// Provide space for the full unsigned byte range plus a guard on each side.
		// Never read the mapped D3D11 buffer, including on an audit failure.
		template <class Reference>
		[[nodiscard]] __declspec(noinline) Outcome Compare(const void* input, const float* origin, std::uint8_t word, Reference& reference) noexcept
		{
			const auto before = _mm_getcsr();
			alignas(16) float predicted[words];
			if (!SetupGeometryPack::TryPack(predicted, input, origin))
				return RejectedFP;
			const auto expectedFlags = _mm_getcsr();
			_mm_setcsr(before);
			constexpr auto guard = 0x52E9705Bu;
			alignas(16) std::uint32_t scratch[1 + 255 + words + 1];
			auto* out = scratch + 1 + word;
			out[-1] = out[words] = guard;
			for (std::size_t i = 0; i < words; ++i)
				out[i] = ~std::bit_cast<std::uint32_t>(predicted[i]);
			const auto result = reference(scratch + 1);
			const auto actualFlags = _mm_getcsr();
			_mm_setcsr(before);
			return result == 0 && expectedFlags == actualFlags && out[-1] == guard && out[words] == guard &&
			               std::memcmp(predicted, out, sizeof(predicted)) == 0 ?
			           Verified :
			           Mismatch;
		}

		// Contract: width() returns the live capacity in bytes, or zero. The only
		// result allowing the caller to omit the original call is Applied.
		template <std::size_t Index, class Group, class Shader, class Width, class Reference>
		[[nodiscard]] inline Outcome Evaluate(Mode mode, Site& site, bool inWorld, Group* group, const Shader* shader,
			const void* input, const float* origin, const void* scratch, std::uint32_t selector, Width width, Reference reference,
			const WriteWindow& window) noexcept
		{
			static_assert(Index < calls.size());
			if (mode == Mode::Stock)
				return Stock;
			if (!inWorld)
				return OutsideWorld;
			if (!shader || !group || group != &shader->constantBuffers[2] || selector != selectors[Index] || !input || !origin ||
				!group->buffer || !group->data || group->data == scratch)
				return WrongGroup;

			if (!window.Matches(group->buffer, group->data))
				return MissingMap;
			const auto word = static_cast<std::uint8_t>(shader->constantTable[selector]);
			if (word == 0xFF)
				return InvalidWindow;
			const auto base = reinterpret_cast<std::uintptr_t>(group->data);
			const auto end = (word + words) * sizeof(float);
			if (base > UINTPTR_MAX - end || base % alignof(float))
				return InvalidWindow;
			if (Overlaps(base + word * sizeof(float), words * sizeof(float), reinterpret_cast<std::uintptr_t>(input), 52) ||
				Overlaps(base + word * sizeof(float), words * sizeof(float), reinterpret_cast<std::uintptr_t>(origin), 12))
				return Aliased;
			const auto serial = window.serial;
			const auto before = _mm_getcsr();
			if ((before & 0x1F80) != 0x1F80)
				return RejectedFP;
			const auto bytes = static_cast<std::size_t>(width(group->buffer));
			if (_mm_getcsr() != before)
				_mm_setcsr(before);
			if (serial != window.serial || !window.Matches(group->buffer, group->data))
				return MissingMap;
			if (bytes < end || static_cast<std::uint8_t>(shader->constantTable[selector]) != word)
				return InvalidWindow;
			if (mode == Mode::Check || site.counts[Verified] < warmup || ++site.candidates % interval == 0)
				return Compare(input, origin, word, reference);

			auto* dest = static_cast<float*>(group->data) + word;
			return SetupGeometryPack::TryPack(dest, input, origin) ? Applied : RejectedFP;
		}
	}
}
