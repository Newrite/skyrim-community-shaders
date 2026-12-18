#pragma once

#include <d3d11.h>
#include <wrl/client.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>
#include <utility>

namespace DepthOcclusion
{
	enum class Material : uint8_t
	{
		Static,
		Landscape,
		ObjectLOD,
		Alpha,
		Skinned,
		Other,
		Count
	};

	enum class Status : uint8_t
	{
		Pending,
		GpuUnavailable,
		UnexpectedTarget,
		ColorOrUav,
		PixelShader,
		StreamOutput,
		Predication,
		DepthState,
		Resolved
	};

	struct Sample
	{
		uint32_t frame;
		uint32_t ordinal;
		Material material;
		uint32_t indexCount;
		D3D11_COMPARISON_FUNC depthFunc{};
		Status status{ Status::Pending };
		uint64_t survivingSamples{};
	};

	struct Report
	{
		uint32_t frames{};
		uint32_t stride{};
		uint32_t budget{};
		bool queryFailure{};
		uint64_t budgetDropped{};
		std::array<uint64_t, static_cast<std::size_t>(Material::Count)> calls{};
		std::vector<Sample> samples;
	};

	// Single instance on the thread issuing the immediate-context commands.
	// Call Arm outside rendering. Read the report on that thread after Done().
	class Probe
	{
	public:
		bool Arm(ID3D11DeviceContext* context, uint32_t frames, uint32_t stride, uint32_t budget);
		void BeginFrame();
		void EndFrame() noexcept;
		void BeginDepth(ID3D11DepthStencilView* expectedMainDSV) noexcept;
		void EndDepth() noexcept;
		bool Done() const noexcept { return !context; }
		Report TakeReport() noexcept { return std::move(report); }
		void Abort() noexcept;
		uint32_t MeasuredFrames() const noexcept { return frame < report.frames ? frame : report.frames; }

		class Draw
		{
		public:
			Draw(Probe& probe, ID3D11DeviceContext* context, Material material, uint32_t indexCount);
			~Draw();
			Draw(const Draw&) = delete;
			Draw& operator=(const Draw&) = delete;

		private:
			ID3D11DeviceContext* context{};
			ID3D11Query* query{};
		};

	private:
		static constexpr uint32_t queryCount = 64;
		static constexpr uint32_t expiry = 120;

		struct Slot
		{
			Microsoft::WRL::ComPtr<ID3D11Query> query;
			std::size_t sample{};
		};

		void Collect();
		ID3D11Query* Start(Material material, uint32_t indexCount);
		Status CheckState(Sample& sample);

		Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
		ID3D11DepthStencilView* expectedDSV{};
		std::array<Slot, queryCount> slots;
		Report report;
		uint32_t frame{};
		uint32_t ordinal{};
		uint32_t emitted{};
		uint32_t phase{};
		uint32_t uavCount{};
		bool frameActive{};
	};
}
