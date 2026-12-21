#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <immintrin.h>

namespace FramePipeline::Shadows::Detail
{
	inline constexpr std::size_t CascadeCount = 4;
	inline constexpr std::size_t RecordCapacity = 1024;
	inline constexpr std::size_t TableCapacity = 2 * RecordCapacity;
	inline constexpr uint64_t MaxAge = 8;
	inline constexpr std::size_t ProbeLimit = 6;
	inline constexpr uint32_t ActivePlanes = 0x3F;
	inline constexpr uint32_t Precision = 0x20;
	inline constexpr uint32_t Status = 0x3F;
	using Words = std::array<uint32_t, 4>;
	using Planes = std::array<Words, 6>;

	struct View
	{
		uint64_t epoch{};
		uint64_t frame{};
		uintptr_t culler{};
		uint32_t control{};
		Planes planes{};

		bool SameInputs(const View& other) const noexcept
		{
			return epoch == other.epoch && culler == other.culler &&
				control == other.control && planes == other.planes;
		}

		bool Recent(uint64_t currentEpoch, uint64_t currentFrame) const noexcept
		{
			return epoch && epoch == currentEpoch && frame < currentFrame && currentFrame - frame <= MaxAge;
		}
	};

	struct Sample
	{
		uintptr_t geometry{};
		Words sphere{};
	};

	struct Request
	{
		View view;
		std::size_t count{};
		std::array<Sample, RecordCapacity> samples;
	};

	struct Certificate
	{
		Words sphere{};
		uint8_t rejects{};
		uint8_t inexact{};
		uint8_t valid{};

		bool Rejects(uint32_t active, uint32_t mxcsr) const noexcept
		{
			const auto failures = active & rejects & ActivePlanes;
			if (!failures)
				return false;
			const auto prefix = (2u << std::countr_zero(failures)) - 1u;
			const auto evaluated = active & prefix;
			return (evaluated & ~valid) == 0 &&
				((evaluated & inexact) == 0 || (mxcsr & Precision) != 0);
		}
	};

	inline bool SupportedControl(uint32_t mxcsr) noexcept
	{
		// All exceptions masked, round-to-nearest. Keep DAZ and FTZ exact.
		return (mxcsr & 0x7F80) == 0x1F80;
	}

	inline bool NormalOrZero(uint32_t word) noexcept
	{
		const auto magnitude = word & 0x7FFFFFFFu;
		return !magnitude || (magnitude >= 0x00800000u && magnitude < 0x7F800000u);
	}

	inline std::size_t Slot(uintptr_t token) noexcept
	{
		const auto mixed = (static_cast<uint64_t>(token) >> 4) * 0x9E3779B97F4A7C15ULL;
		return static_cast<std::size_t>(mixed >> (64 - std::countr_zero(TableCapacity)));
	}

	struct Plan
	{
		struct Entry
		{
			uintptr_t geometry{};
			Certificate certificate{};
		};

		View view;
		std::size_t size{};
		std::array<Entry, TableCapacity> entries{};

		const Certificate* Find(uintptr_t token) const noexcept
		{
			const auto offset = Slot(token);
			for (std::size_t n = 0; n < ProbeLimit; ++n) {
				const auto& entry = entries[(offset + n) & (TableCapacity - 1)];
				if (entry.geometry == token)
					return &entry.certificate;
				if (!entry.geometry)
					break;
			}
			return nullptr;
		}

		void Put(uintptr_t token, const Certificate& certificate) noexcept
		{
			const auto offset = Slot(token);
			for (std::size_t n = 0; n < ProbeLimit; ++n) {
				auto& entry = entries[(offset + n) & (TableCapacity - 1)];
				if (entry.geometry == token)
					return;
				if (!entry.geometry) {
					entry = { token, certificate };
					++size;
					return;
				}
			}
		}
	};

#if defined(_MSC_VER)
#pragma float_control(precise, on, push)
#pragma fenv_access(on)
#endif
	inline Certificate Prepare(const Words& sphere, const Planes& planes, uint32_t control) noexcept
	{
		Certificate result{ sphere };
		if (!SupportedControl(control) || !NormalOrZero(sphere[3]) ||
			sphere[3] == 0 || (sphere[3] & 0x80000000u))
			return result;
		for (const auto word : sphere)
			if (!NormalOrZero(word))
				return result;

		const auto scalar = [](uint32_t word) {
			return _mm_set_ss(std::bit_cast<float>(word));
		};
		const auto saved = _mm_getcsr();
		for (std::size_t i = 0; i < planes.size(); ++i) {
			const auto& p = planes[i];
			if (!NormalOrZero(p[0]) || !NormalOrZero(p[1]) || !NormalOrZero(p[2]) || !NormalOrZero(p[3]))
				continue;
			_mm_setcsr(control & ~Status);
			const auto x = _mm_mul_ss(scalar(sphere[0]), scalar(p[0]));
			const auto y = _mm_mul_ss(scalar(sphere[1]), scalar(p[1]));
			const auto z = _mm_mul_ss(scalar(sphere[2]), scalar(p[2]));
			const auto distance = _mm_sub_ss(_mm_add_ss(_mm_add_ss(y, x), z), scalar(p[3]));
			const bool reject = _mm_comile_ss(distance, scalar(sphere[3] ^ 0x80000000u));
			const auto status = _mm_getcsr() & Status;
			if (status & ~Precision)
				continue;
			const auto bit = static_cast<uint8_t>(1u << i);
			result.valid |= bit;
			if (reject)
				result.rejects |= bit;
			if (status & Precision)
				result.inexact |= bit;
		}
		_mm_setcsr(saved);
		return result;
	}
#if defined(_MSC_VER)
#pragma fenv_access(off)
#pragma float_control(pop)
#endif

	inline void Build(const Request& request, Plan& plan) noexcept
	{
		plan.view = request.view;
		for (std::size_t i = 0; i < request.count; ++i) {
			const auto& sample = request.samples[i];
			const auto certificate = Prepare(sample.sphere, request.view.planes, request.view.control);
			if (sample.geometry && certificate.rejects)
				plan.Put(sample.geometry, certificate);
		}
	}
}
