#pragma once

#include <d3d11.h>
#include <wrl/client.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace DepthOcclusion
{
	enum class Mode : uint8_t
	{
		Visibility,
		Cpu,
		Gpu,
		GpuControl
	};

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
		Resolved,
		Disjoint
	};

	struct Dispatch
	{
		Material material{ Material::Other };
		uint32_t ordinal{};
		uint32_t technique{};
		ID3D11Buffer* vertexBuffer{};
		ID3D11Buffer* indexBuffer{};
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
		uint32_t dispatchOrdinal{};
		uint32_t technique{};
		std::optional<double> cpuMs;
		std::optional<double> gpuMs;
	};

	struct Report
	{
		uint32_t frames{};
		uint32_t stride{};
		uint32_t budget{};
		Mode mode{};
		bool queryFailure{};
		uint64_t budgetDropped{};
		std::array<uint64_t, static_cast<std::size_t>(Material::Count)> calls{};
		std::vector<Sample> samples;
	};

	Status CheckVisibilityState(ID3D11DeviceContext* context, ID3D11DepthStencilView* expectedMainDSV,
		uint32_t uavCount, D3D11_COMPARISON_FUNC& depthFunc);

	// Single instance on the thread issuing the immediate-context commands.
	// Call Arm outside rendering. Read the report on that thread after Done().
	class Probe
	{
	public:
		bool Arm(ID3D11DeviceContext* context, uint32_t frames, uint32_t stride, uint32_t budget, Mode mode = Mode::Visibility);
		void BeginFrame();
		void EndFrame() noexcept;
		bool BeginDepth(ID3D11DepthStencilView* expectedMainDSV) noexcept;
		void EndDepth() noexcept;
		Dispatch MarkDispatch(Material material, bool geometryKnown, uint32_t technique,
			ID3D11Buffer* vertexBuffer, ID3D11Buffer* indexBuffer) noexcept;
		bool Done() const noexcept { return !context; }
		Report TakeReport() noexcept { return std::move(report); }
		void Abort() noexcept;
		uint32_t MeasuredFrames() const noexcept { return frame < report.frames ? frame : report.frames; }

		class Draw
		{
		public:
			Draw(Probe& probe, ID3D11DeviceContext* context, Dispatch dispatch, uint32_t indexCount);
			~Draw();
			Draw(const Draw&) = delete;
			Draw& operator=(const Draw&) = delete;

		private:
			ID3D11DeviceContext* context{};
			ID3D11Query* query{};
			ID3D11Query* endTimestamp{};
			Sample* cpuSample{};
			std::chrono::steady_clock::time_point started;
		};

	private:
		static constexpr uint32_t queryCount = 64;
		static constexpr uint32_t expiry = 120;

		struct Slot
		{
			Microsoft::WRL::ComPtr<ID3D11Query> query;
			std::size_t sample{};
		};

		struct TimestampPair
		{
			Microsoft::WRL::ComPtr<ID3D11Query> begin, end;
			std::size_t sample{};
		};

		struct TimestampFrame
		{
			Microsoft::WRL::ComPtr<ID3D11Query> disjoint;
			std::array<TimestampPair, 16> pairs;
			uint32_t frame{};
			uint32_t used{};
		};

		void CollectVisibility();
		void CollectTimestamps();
		Sample* Select(Dispatch dispatch, uint32_t indexCount);
		ID3D11Query* Visibility(Sample& sample);
		TimestampPair* Timing(Sample& sample);
		bool MatchesDispatch(const Dispatch& dispatch);
		Status CheckTimingTarget();

		Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
		ID3D11DepthStencilView* expectedDSV{};
		std::array<Slot, queryCount> slots;
		std::array<TimestampFrame, 8> timestampFrames;
		TimestampFrame* currentTimestamps{};
		Report report;
		uint32_t frame{};
		uint32_t ordinal{};
		uint32_t dispatchOrdinal{};
		uint32_t emitted{};
		uint32_t phase{};
		uint32_t uavCount{};
		bool frameActive{};
	};
}
