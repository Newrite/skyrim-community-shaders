#pragma once

#include "WaterPackets.h"

namespace WaterPackets
{
	struct alignas(16) Matrix
	{
		std::array<float, 16> rows;
	};

	// Match the Water setup's observed D3DXMatrixMultiplyTranspose and
	// D3DXMatrixMultiply imports on SE 1.5.97. Resolve and verify at install.
	using MatrixProduct = Matrix* (*)(Matrix*, const Matrix*, const Matrix*);

	struct View
	{
		Matrix selectedNativeViewProjection;
		std::array<float, 3> origin;
		std::array<float, 3> previousOrigin;
		MatrixProduct multiplyTranspose;
		MatrixProduct multiply;
	};

	struct Transform
	{
		// Native NiTransform order: three rotation rows, translation, scale.
		std::array<float, 9> rotation;
		std::array<float, 3> translation;
		float scale;
	};
	static_assert(sizeof(Transform) == 52);

	// The caller snapshots the view and ObjectUV before the native geometry
	// chain, then audits against captured native b2 rows in the first live run.
	// This routine does not touch the renderer's global rebase origins.
	bool BuildTile(Tile&, const Transform&, const View&, const std::array<float, 4>& objectUV);
}
