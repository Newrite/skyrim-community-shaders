#pragma once

// CSVLOD01 is the contents of the NiBinaryExtraData named CSViewLOD.
// There is no scene graph traversal or persistent engine pointer in this parser.
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>

namespace LabViewLOD
{
	using Bytes = std::span<const std::uint8_t>;
	inline constexpr std::uint32_t Shadow = 1, Reflection = 2;

	struct Level
	{
		std::uint32_t passes{};
		float error{};
		Bytes indices;  // borrowed, potentially unaligned, little endian R16
	};

	struct Collection
	{
		std::array<Level, 8> levels{};
		std::uint32_t count{};
	};

	inline std::uint32_t Checksum(Bytes bytes) noexcept
	{
		std::uint32_t result = ~0u;
		for (auto b : bytes) {
			result ^= b;
			for (int i = 0; i < 8; ++i)
				result = (result >> 1) ^ ((0u - (result & 1u)) & 0xEDB88320u);
		}
		return ~result;
	}

	template <class T>
	inline T Read(Bytes bytes, std::size_t offset) noexcept
	{
		T result;
		std::memcpy(&result, bytes.data() + offset, sizeof(T));
		return result;
	}

	// Signature checks reject stale assets. They are not permission to draw.
	// Callers still verify source bytes, exact state, and the approved index set.
	inline std::optional<Collection> Parse(Bytes blob, std::string_view leaf, std::uint32_t stride,
		Bytes vertices, Bytes indices) noexcept
	{
		if (blob.size() < 40 || blob.size() > (4u << 20) || std::memcmp(blob.data(), "CSVLOD01", 8) != 0 ||
			(stride != 28 && stride != 32) || vertices.empty() || vertices.size() % stride != 0 ||
			vertices.size() / stride > 65535 || indices.empty() || indices.size() % 6 != 0 || indices.size() / 6 > 65535 ||
			leaf.empty() || leaf.size() > 255 || leaf.find('\0') != std::string_view::npos)
			return {};
		const auto u32 = [&](std::size_t at) { return Read<std::uint32_t>(blob, at); };
		const auto end = blob.size() - 4;
		const auto count = u32(28);
		if (u32(8) != stride || u32(12) != vertices.size() / stride || u32(16) != indices.size() / 2 ||
			!count || count > 8 || u32(32) != leaf.size() || leaf.size() > end - 36 ||
			std::memcmp(blob.data() + 36, leaf.data(), leaf.size()) != 0 ||
			u32(end) != Checksum(blob.first(end)) || u32(20) != Checksum(vertices) || u32(24) != Checksum(indices))
			return {};
		Collection result{};
		std::size_t offset = 36 + leaf.size(), previousSize = indices.size();
		float previousError = 0;
		for (std::uint32_t i = 0; i < count; ++i) {
			if (end - offset < 12)
				return {};
			const auto mask = u32(offset);
			const auto error = Read<float>(blob, offset + 4);
			const auto n = u32(offset + 8);
			offset += 12;
			if (mask < 1 || mask > 3 || !std::isfinite(error) || error <= 0 || error < previousError ||
				!n || n % 3 != 0 || n >= previousSize / 2 || n > (end - offset) / 2)
				return {};
			const auto bytes = blob.subspan(offset, 2 * n);
			for (std::size_t j = 0; j < bytes.size(); j += 6) {
				const auto a = Read<std::uint16_t>(bytes, j), b = Read<std::uint16_t>(bytes, j + 2), c = Read<std::uint16_t>(bytes, j + 4);
				if (a >= vertices.size() / stride || b >= vertices.size() / stride || c >= vertices.size() / stride ||
					a == b || a == c || b == c)
					return {};
			}
			result.levels[i] = { mask, error, bytes };
			previousSize = bytes.size();
			previousError = error;
			offset += previousSize;
		}
		if (offset != end)
			return {};
		result.count = count;
		return result;
	}

	// Utility VS uses mul(clipFromLocal, float4(local, 1)). Return the exact
	// maximum screen scale of this orthographic map, including the world
	// transform. Refuse a perspective projection or a collapsed axis.
	inline float ShadowScale(const std::array<float, 16>& clip, float width, float height) noexcept
	{
		if (!(width > 0 && height > 0 && clip[15] > 1e-5f) ||
			!std::isfinite(width) || !std::isfinite(height) || clip[12] || clip[13] || clip[14])
			return 0;
		for (const float v : clip)
			if (!std::isfinite(v))
				return 0;
		double a = 0, b = 0, d = 0;
		for (unsigned i = 0; i < 3; ++i) {
			const auto x = 0.5 * width * clip[i] / clip[15];
			const auto y = 0.5 * height * clip[i + 4] / clip[15];
			a += x*x;
			b += x*y;
			d += y*y;
		}
		if (!(a*d > b*b))
			return 0;
		const auto result = static_cast<float>(std::sqrt(0.5 * (a+d+std::hypot(a-d, 2*b))));
		return std::isfinite(result) ? result : 0;
	}

	// Level zero means the original engine draw. Use separate history for each
	// reference, view and cascade, reset on stream/camera discontinuities.
	// Input is projected pixels per local unit, including object scale.
	inline std::uint32_t Choose(const Collection& data, std::uint32_t pass, float pixelsPerUnit,
		float tolerance, std::uint32_t approvedMask, std::uint32_t previous = 0) noexcept
	{
		if ((pass != Shadow && pass != Reflection) || !std::isfinite(pixelsPerUnit) || pixelsPerUnit <= 0 ||
			!std::isfinite(tolerance) || tolerance <= 0 || data.count > data.levels.size())
			return 0;
		// Moving to coarser geometry requires a 20% margin. The hard error
		// limit still applies while retaining a previously chosen level.
		if (previous > data.count || (previous &&
			(!(data.levels[previous - 1].passes & pass) || !(approvedMask & (1u << (previous - 1))))))
			previous = 0;
		for (std::uint32_t i = data.count; i > 0; --i) {
			const auto& level = data.levels[i - 1];
			if ((level.passes & pass) && (approvedMask & (1u << (i - 1))) &&
				level.error * pixelsPerUnit <= tolerance * (i > previous ? 0.8f : 1.0f))
				return i;
		}
		return 0;
	}
}
