#pragma once

#include <d3d11_1.h>
#include <wrl/client.h>
#include <array>
#include <cstdint>
#include <span>

namespace WaterPackets
{
	inline constexpr uint32_t Capacity = 4096;
	// Keep in sync with Common/WaterPackets.hlsli. LandscapeSeams owns t117 and t118.
	inline constexpr uint32_t MatrixRegister = 107;
	inline constexpr uint32_t OrderRegister = 108;
	static_assert(OrderRegister == MatrixRegister + 1);

	// Copy the native b2 rows in register order. Projection stores the rows
	// used by mul(transpose(TextureProj), position) in the native pixel shader.
	struct alignas(16) Tile
	{
		std::array<float, 16> world;
		std::array<float, 16> previousWorld;
		std::array<float, 16> worldViewProjection;
		std::array<float, 16> textureProjection;
		std::array<float, 4> objectUV;
		std::array<float, 4> cellTexCoord;
	};
	static_assert(sizeof(Tile) == 288);

	struct DrawRange
	{
		uint32_t indexCount;
		uint32_t startIndex;
		int32_t baseVertex;
	};

	enum class Mode : uint8_t { Off, Observe, Apply };
	enum class Phase : uint8_t { Mask = 0, Color = 1 };
	constexpr uint32_t PhaseBit(Phase phase) { return 1u << static_cast<uint32_t>(phase); }

	struct Result
	{
		uint64_t inspected{};
		uint64_t accepted{};
		uint64_t unsupported{};
		uint64_t modeFallback{};
		uint64_t overflow{};
		uint64_t underMinimum{};
		uint64_t invalidSelection{};
		uint64_t resourcesUnavailable{};
		uint64_t mappingFailure{};
		uint64_t staleOrDuplicateDraw{};
		uint64_t busyCompute{}, badDevice{}, badReadback{}, verifiedArgs{};
		uint64_t dispatches{}, directDraws{};
		std::array<uint64_t, 2> draws{};
		std::array<uint64_t, 2> represented{};
	};

	// Render-thread owner. The caller must certify selection and shader epochs
	// before Prepare and leave every native pass in place on any false return.
	class Backend
	{
	public:
		bool Initialize(ID3D11DeviceContext*, ID3D11ComputeShader*);
		void SetMode(Mode mode);
		std::span<const uint32_t, 2> PreparedCounts() const { return counts_; }
		const Result& Counters() const { return stats_; }
		void ClearCounters() { stats_ = {}; }

		// Native selection order is authoritative. Each input record is in that
		// order, with bit 0 for mask and bit 1 for color. Sharing one Prepare
		// requires that both per-phase subsequences preserve the supplied order.
		bool Prepare(uint64_t token, DrawRange, std::span<const Tile>,
			std::span<const uint32_t> membership, uint32_t phaseMask, bool certified, bool direct = false);

		// Called after one representative native geometry setup and pipeline
		// commit, in the same position in the target phase. The shader pair
		// changes only per-tile payload reads. All other graphics state is native.
		bool Draw(uint64_t token, Phase, ID3D11VertexShader*, ID3D11PixelShader*);
		// Synchronous one-shot diagnostic. Never use in a timing window.
		bool CheckArguments(uint64_t token, Phase phase, DrawRange expected);
		void Invalidate();

	private:
		template <class T> using ComPtr = Microsoft::WRL::ComPtr<T>;
		struct Stream
		{
			ComPtr<ID3D11Buffer> buffer;
			ComPtr<ID3D11ShaderResourceView> srv;
			ComPtr<ID3D11UnorderedAccessView> uav;
		};
		ComPtr<ID3D11DeviceContext1> context_;
		ComPtr<ID3D11ComputeShader> compute_;
		ComPtr<ID3D11Device> device_;
		Stream tiles_, membership_, order_, arguments_;
		std::array<ComPtr<ID3D11ShaderResourceView>, 2> phaseOrder_;
		ComPtr<ID3D11ShaderResourceView> identity_;
		DrawRange directRange_{};
		ComPtr<ID3D11Buffer> parameters_;
		std::array<uint32_t, 2> counts_{};
		uint64_t token_{};
		uint32_t pending_{};
		Mode mode_ = Mode::Off;
		Result stats_{};
	};
}
