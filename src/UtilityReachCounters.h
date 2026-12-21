#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace UtilityWorldCapture::Reach
{
	inline constexpr std::size_t kTrampolineBytes = 2 * 14;
	inline constexpr unsigned kDepthCalls = 16;

	enum class Event : unsigned
	{
		Outer, WrongOuter, BlendActive, DepthRejected, DepthAccepted,
		SetupSeen, SetupCaller, SetupPass, Shape, Alpha, UnavailableShader,
		RawExact, RawStrippedLowBits, RawOther, ModifiedOther, NativePS,
		Table, WorldPool, SetupArmed, Mapped, Affine, Copied, Unmapped,
		Pending, TakeAttempt, TakeRejected, TakeAccepted,
		GeometryBuffers, ShaderWitness, WriterHooks, WriterRevoked, WriterEnroll,
		MapProof, UnmapProof, AffineProof, TransposeProof, SetupClose, OrdinaryIndexed, TakeLease, Count,
	};

	inline constexpr std::array<const char*, static_cast<unsigned>(Event::Count)> kNames{
		"outer", "wrongOuter", "terrainBlendActive", "depthRejected", "depthAccepted",
		"setupSeen", "wrongSetupCaller", "wrongSetupPass", "shape", "alpha", "unavailableShader",
		"raw2000", "rawWithStrippedLowBits", "rawOther", "modifiedOther", "nativePS",
		"table", "worldPool", "setupArmed", "mapped", "affine", "copied", "unmapped",
		"pending", "takeAttempt", "takeRejected", "takeAccepted",
		"geometryBuffers", "shaderWitness", "writerHooks", "writerRevoked", "writerEnroll",
		"mapProof", "unmapProof", "affineProof", "transposeProof", "setupClose", "ordinaryIndexed", "takeLease",
	};

	constexpr bool OrdinaryDepthRaw(std::uint32_t raw) noexcept
	{
		// The native no-PS VS lookup clears VC, Texture, Normals and BinormalTangent.
		return (raw & ~0x1Bu) == 0x2000;
	}

	constexpr Event Raw(std::uint32_t raw) noexcept
	{
		if (raw == 0x2000)
			return Event::RawExact;
		return OrdinaryDepthRaw(raw) ? Event::RawStrippedLowBits : Event::RawOther;
	}

	struct Counters
	{
		std::array<unsigned, kNames.size()> values{};
		unsigned nesting{}, completed{};
		std::uint32_t rawSample{}, modifiedSample{};
		bool haveRawSample{}, haveModifiedSample{};

		bool Open() noexcept
		{
			if (completed == kDepthCalls)
				return false;
			++nesting;
			return true;
		}

		bool Close() noexcept
		{
			if (!nesting || --nesting)
				return false;
			return ++completed == kDepthCalls;
		}

		void Hit(Event event) noexcept
		{
			if (nesting)
				++values[static_cast<unsigned>(event)];
		}

		void Descriptors(std::uint32_t raw, std::uint32_t modified) noexcept
		{
			if (!nesting)
				return;
			const auto kind = Raw(raw);
			Hit(kind);
			if (kind != Event::RawExact && !haveRawSample) {
				rawSample = raw;
				haveRawSample = true;
			}
			if (modified != 0x2000) {
				Hit(Event::ModifiedOther);
				if (!haveModifiedSample) {
					modifiedSample = modified;
					haveModifiedSample = true;
				}
			}
		}
	};
}
