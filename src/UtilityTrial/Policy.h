#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace UtilityTrial
{
	// Offline-testable decisions. Only Pilot can replace the original vertex
	// shader. Each Pilot frame can change at most one matching original draw.
	enum class Mode : std::uint8_t { Stock, Survey, Qualify, Verify, Pilot };
	inline constexpr std::array modes{ "stock", "survey", "qualify", "verify", "pilot" };

	enum class Result : std::size_t
	{
		Competing, Caller, Capture, Context, NonFinite, Unsupported, Budget,
		Shader, Bytecode, Stages, IA, Output, Predicate, World, FrameBuffer,
		FrameSource, Occupied, Identity, Query, Transport, Reentered, Expired, Stale,
		Allocation, Bind, Restore, MissingProof, OracleReject, OraclePending,
		Ready, Changed, Count
	};
	inline constexpr std::array labels{ "competing", "caller", "capture", "context", "nonFinite", "unsupported",
		"budget", "shader", "bytecode", "stages", "ia", "output", "predicate", "world", "frameBuffer",
		"frameSource", "occupied", "identity", "query", "transport", "reentered", "expired", "stale",
		"allocation", "bind", "restore", "missingProof", "oracleReject", "oraclePending", "ready", "changed" };
	static_assert(labels.size() == static_cast<std::size_t>(Result::Count));

	struct Counters
	{
		std::array<std::uint64_t, labels.size()> counts{};
		std::uint64_t depthDraws{}, ordinary{}, pending{}, captured{}, checks{}, eligible{}, guarded{};
		std::uint64_t proofMesh{}, uploaded{}, invoked{}, restored{}, skipped{}, opportunities{}, proofMiss{};
		std::uint64_t submitted{}, passed{}, failed{}, empty{}, changedPixels{}, differingPixels{};
		void Note(Result value) noexcept { ++counts[static_cast<std::size_t>(value)]; }
	};

	struct Limit
	{
		std::uint64_t id{}, deadline{};
		Mode mode{};
		std::uint32_t frames{}, scans{}, start{};

		[[nodiscard]] bool Active(std::uint64_t current, std::uint64_t now, std::uint32_t framesDone) const noexcept
		{
			return id && current == id && framesDone < frames && now < deadline;
		}

		[[nodiscard]] bool UsesDevice() const noexcept { return mode >= Mode::Qualify; }
		[[nodiscard]] bool CanSubmit() const noexcept { return mode == Mode::Verify || mode == Mode::Pilot; }
	};

	// Move the checked interval across the whole population. After the first
	// full count, gaps larger than the per-frame quota cannot starve the tail.
	struct Window
	{
		std::uint32_t offset{}, count{}, inspected{};
		bool touched{};

		void Restart(std::uint32_t seed) noexcept
		{
			offset = seed;
			count = inspected = 0;
			touched = false;
		}

		[[nodiscard]] bool Inspect(std::uint32_t quota) noexcept
		{
			const auto ordinal = count++;
			if (touched || ordinal < offset || inspected >= quota)
				return false;
			++inspected;
			return true;
		}

		void Advance() noexcept
		{
			const auto next = static_cast<std::uint64_t>(offset) + inspected;
			Restart(next >= count ? 0u : static_cast<std::uint32_t>(next));
		}
	};

	template <class Words>
	[[nodiscard]] constexpr bool Finite(const Words& data) noexcept
	{
		for (auto word : data)
			if ((word & 0x7F800000u) == 0x7F800000u)
				return false;
		return true;
	}

	[[nodiscard]] constexpr bool WholeRange(std::uint32_t first, std::uint32_t registers,
		std::uint32_t byteWidth, std::uint32_t end) noexcept
	{
		return first == 0 && registers <= 4096 && byteWidth >= end &&
		       registers >= (end + 15u) / 16u;
	}

	[[nodiscard]] constexpr bool EligiblePilot(std::uint64_t key, std::uint64_t passed, bool mesh,
		bool matches, bool fresh, bool touched) noexcept
	{
		return key != 0 && key == passed && mesh && matches && fresh && !touched;
	}
}
