#pragma once

#include <cstdint>
#include <memory>

struct ID3D11Buffer;
struct ID3D11DeviceContext;

namespace GpuCasterSnapshot
{
	inline constexpr uint32_t capacity = 6;

	enum class ScanRejection : uint8_t { None, InvalidStride, Budget, Range, BufferAllocation, ViewAllocation };

	struct Range
	{
		ID3D11Buffer* source;
		uint32_t firstConstant, constantCount, byteWidth;
	};

	class Stream
	{
	public:
		Stream();
		~Stream();
		Stream(const Stream&) = delete;
		Stream& operator=(const Stream&) = delete;

		bool Initialize(ID3D11DeviceContext*, const wchar_t* shaderPath);
		bool Ready(ID3D11DeviceContext*) const noexcept;

		// Copy the native binding as it exists at the call. A WRITE_DISCARD
		// or a same-address reuse afterward cannot change the snapshot.
		bool Capture(uint32_t slot, Range world, Range view) noexcept;
		ID3D11Buffer* CapturedWorld(uint32_t slot) const noexcept;
		ID3D11Buffer* CapturedView(uint32_t slot) const noexcept;

		// Issue one compute dispatch for the whole packet. A false result
		// leaves the captured native constant buffers available for replay.
		bool Prepare(uint32_t instances, ID3D11Buffer* positions, uint32_t stride,
			uint32_t vertexCount, uint32_t indices, uint32_t first, int32_t base, bool cull,
			bool* scannedPositions = nullptr, ScanRejection* unavailable = nullptr) noexcept;

		// The caller binds qualified shadow raster/IA/output state first.
		// It owns restoration of the vertex shader and t0 as part of that state.
		void Draw(bool clampDepth) noexcept;

	private:
		struct Data;
		std::unique_ptr<Data> data_;
	};
}
