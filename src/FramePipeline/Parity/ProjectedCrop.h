#pragma once

#include "FramePipeline/Sources/SourceData.h"
#include "UtilityTrial/UtilityOraclePolicy.h"

#include <array>
#include <bit>

namespace FramePipeline::Parity
{
	using ProjectionWords = std::array<std::uint32_t, 16>;
	enum class CullFace { None, Front, Back };

	struct CropProjection
	{
		const Sources::StaticSource& source;
		const ProjectionWords& world;
		const ProjectionWords& view;
	};

	struct CropOwner
	{
		const Sources::StaticSource* source{};
		const ProjectionWords* world{};
	};

	struct PacketCrop
	{
		std::span<const CropOwner> owners;
		const ProjectionWords& view;
	};

	namespace crop
	{
		using Point = utility_oracle::ScreenPoint;
		using Clip = std::array<double, 4>;
		using Rows = std::array<Clip, 4>;

		inline bool Decode(std::uint32_t word, double& out) noexcept
		{
			if ((word & 0x7f800000u) == 0x7f800000u)
				return false;
			out = std::bit_cast<float>(word);
			return true;
		}

		inline bool Compose(const CropProjection& project, Rows& rows) noexcept
		{
			Rows view{}, world{};
			for (unsigned r = 0; r < 4; ++r)
				for (unsigned c = 0; c < 4; ++c)
					if (!Decode(project.view[r * 4 + c], view[r][c]) ||
					    !Decode(project.world[r * 4 + c], world[r][c]))
						return false;
			for (unsigned r = 0; r < 4; ++r)
				for (unsigned c = 0; c < 4; ++c)
					for (unsigned k = 0; k < 4; ++k)
						rows[r][c] += view[r][k] * world[k][c];
			return true;
		}

		inline bool Vertex(const Sources::StaticSource& source, const Rows& rows, std::size_t corner,
			utility_oracle::Viewport view, Point& point) noexcept
		{
			const auto at = corner * 2;
			const auto index = std::to_integer<unsigned>(source.indices[at]) |
			                   std::to_integer<unsigned>(source.indices[at + 1]) << 8;
			if (index >= source.mesh.vertexCount)
				return false;
			const auto* payload = source.vertices.data() + std::size_t{ index } * source.PayloadStride();
			Clip position{ 0, 0, 0, 1 };
			for (unsigned axis = 0; axis < 3; ++axis) {
				std::uint32_t word{};
				std::memcpy(&word, payload + axis * 4, sizeof(word));
				if (!Decode(word, position[axis]))
					return false;
			}
			Clip clip{};
			for (unsigned r = 0; r < 4; ++r)
				for (unsigned c = 0; c < 4; ++c)
					clip[r] += rows[r][c] * position[c];
			// A triangle crossing near/far or the eye is not needed to aim this diagnostic.
			if (clip[3] < 1e-8 || clip[2] < 0 || clip[2] > clip[3])
				return false;
			const double x = clip[0] / clip[3], y = clip[1] / clip[3];
			if (std::abs(x) > 4096 || std::abs(y) > 4096)
				return false;
			point = { double(view.x) + (.5 + .5 * x) * view.width,
			          double(view.y) + (.5 - .5 * y) * view.height };
			return true;
		}

		inline double Cross(Point a, Point b, Point c) noexcept
		{
			return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
		}

		struct Polygon
		{
			std::array<Point, 8> points{};
			unsigned size{};

			void Limit(unsigned axis, double edge, double direction) noexcept
			{
				if (!size)
					return;
				Polygon out;
				const auto distance = [&](Point p) { return ((axis ? p.y : p.x) - edge) * direction; };
				auto last = points[size - 1];
				auto previous = distance(last);
				for (unsigned i = 0; i < size; ++i) {
					const auto p = points[i];
					const auto next = distance(p);
					if ((previous < 0 && next > 0) || (previous > 0 && next < 0)) {
						if (out.size == out.points.size()) {
							size = 0;
							return;
						}
						const auto t = previous / (previous - next);
						out.points[out.size++] = { last.x + t * (p.x - last.x), last.y + t * (p.y - last.y) };
					}
					if (next >= 0) {
						if (out.size == out.points.size()) {
							size = 0;
							return;
						}
						out.points[out.size++] = p;
					}
					last = p;
					previous = next;
				}
				*this = out;
			}

			double Centroid(Point& out) const noexcept
			{
				Point weighted{};
				double total{};
				for (unsigned i = 1; i + 1 < size; ++i) {
					const auto a = points[0], b = points[i], c = points[i + 1];
					const auto area = std::abs(Cross(a, b, c));
					total += area;
					weighted.x += area * (a.x + b.x + c.x);
					weighted.y += area * (a.y + b.y + c.y);
				}
				if (total > 0)
					out = { weighted.x / (3 * total), weighted.y / (3 * total) };
				return total;
			}
		};
	}

	inline constexpr unsigned CropTriangleBudget = 64;

	inline double CropScore(const CropProjection& project, utility_oracle::Viewport view,
		std::uint32_t width, std::uint32_t height, CullFace cull, bool ccwFront,
		utility_oracle::ScreenPoint& out, unsigned budget) noexcept
	{
		const auto& source = project.source;
		crop::Rows rows{};
		if (!budget || !source.mesh.Valid() || source.indices.size() != source.mesh.IndexBytes() ||
		    source.vertices.size() != source.PayloadVertexBytes() || !crop::Compose(project, rows))
			return 0;
		const auto left = (std::max)(0.0, double(view.x)), top = (std::max)(0.0, double(view.y));
		const auto right = (std::min)(double(width), double(view.x) + view.width);
		const auto bottom = (std::min)(double(height), double(view.y) + view.height);
		if (!(right > left && bottom > top))
			return 0;
		const auto triangles = source.mesh.indexCount / 3;
		const auto samples = (std::min)(triangles, budget);
		double bestArea{};
		for (unsigned i = 0; i < samples; ++i) {
			const auto first = 3u * (i * triangles / samples);
			crop::Polygon face;
			auto& p = face.points;
			if (!crop::Vertex(source, rows, first, view, p[0]) ||
			    !crop::Vertex(source, rows, first + 1, view, p[1]) ||
			    !crop::Vertex(source, rows, first + 2, view, p[2]))
				continue;
			const auto winding = crop::Cross(p[0], p[1], p[2]);
			// Screen y increases downward. Positive algebraic area is clockwise on screen.
			const bool front = (winding < 0) == ccwFront;
			if (!winding || (cull == CullFace::Front && front) || (cull == CullFace::Back && !front))
				continue;
			face.size = 3;
			face.Limit(0, left, 1);
			face.Limit(0, right, -1);
			face.Limit(1, top, 1);
			face.Limit(1, bottom, -1);
			crop::Point center{};
			const auto area = face.Centroid(center);
			if (area > bestArea) {
				bestArea = area;
				out = center;
			}
		}
		return bestArea;
	}

	inline bool ChooseCrop(const CropProjection& project, utility_oracle::Viewport view,
		std::uint32_t width, std::uint32_t height, CullFace cull, bool ccwFront,
		utility_oracle::ScreenPoint& out) noexcept
	{
		return CropScore(project, view, width, height, cull, ccwFront, out, CropTriangleBudget) > 0;
	}

	inline bool ChooseCrop(const PacketCrop& packet, utility_oracle::Viewport view,
		std::uint32_t width, std::uint32_t height, CullFace cull, bool ccwFront,
		utility_oracle::ScreenPoint& out) noexcept
	{
		const auto count = packet.owners.size();
		if (count < 2 || count > 8)
			return false;
		const auto budget = CropTriangleBudget / static_cast<unsigned>(count);
		double bestArea{};
		for (const auto& owner : packet.owners) {
			if (!owner.source || !owner.world)
				return false;
			utility_oracle::ScreenPoint aim;
			const double area = CropScore({ *owner.source, *owner.world, packet.view },
				view, width, height, cull, ccwFront, aim, budget);
			if (area > bestArea) {
				bestArea = area;
				out = aim;
			}
		}
		return bestArea > 0;
	}
}
