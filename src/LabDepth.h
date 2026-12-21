#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <memory>
#include "DepthOcclusionProbe.h"
#include <vector>

struct ID3D11DeviceContext;

namespace LabDepth
{
	enum class Mode : uint8_t
	{
		Timing,
		FullTiming,
		Census
	};

	enum class Stage : uint8_t
	{
		Full,
		Engine,
		TerrainBlend
	};

	// Categories describe the immediate-pass call, including the reported alpha-test
	// flag. They do not infer fragment discard or material from a D3D pipeline state.
	enum class Material : uint8_t
	{
		UtilityOpaque,
		UtilityAlpha,
		UtilitySkinned,
		Landscape,
		Other,
		Total
	};

	enum class GpuStatus : uint8_t
	{
		Disabled,
		NoSlot,
		Pending,
		Valid,
		Invalid
	};

	struct Sample
	{
		Stage stage{};
		double cpuMs{};
		std::optional<double> gpuMs;
	};

	struct Frame
	{
		static constexpr std::size_t sampleLimit = 12;
		uint32_t number{};
		uint32_t sampleCount{};
		uint32_t omittedScopes{};
		GpuStatus gpuStatus{ GpuStatus::Disabled };
		std::array<Sample, sampleLimit> samples{};
		std::array<uint32_t, static_cast<std::size_t>(Material::Total)> passes{};
		uint32_t terrainExtraCalls{};
		uint32_t depthCalls{};
	};

	struct Report
	{
		uint32_t captureId{};
		uint32_t requestedFrames{};
		Mode mode{};
		bool queryFailure{};
		std::vector<Frame> frames;
	};

	// Arm and Read can be called from the control thread. All other entry
	// points must run on the thread issuing the immediate-context commands.
	bool Arm(uint32_t frames, Mode mode = Mode::Timing);
	std::optional<Report> Read();
	void BeginFrame(ID3D11DeviceContext* context);
	void EndFrame();
	bool Counting() noexcept;
	void CountPass(Material material, bool terrainExtra = false) noexcept;

	struct OcclusionResult
	{
		uint32_t captureId{};
		uint32_t measuredFrames{};
		DepthOcclusion::Report report;
	};

	bool ArmOcclusion(uint32_t frames, uint32_t stride, uint32_t budget,
		DepthOcclusion::Mode mode = DepthOcclusion::Mode::Visibility);
	bool OcclusionBusy() noexcept;
	bool Busy() noexcept;
	std::shared_ptr<const OcclusionResult> ReadOcclusion();
	void BeginOcclusionFrame(ID3D11DeviceContext* context, bool drawHookAvailable);
	bool InOcclusionDepth(ID3D11DeviceContext* drawContext = nullptr) noexcept;
	std::optional<D3D11_VIEWPORT> TakePrepassViewport() noexcept;
	DepthOcclusion::Probe::Draw OcclusionDraw(ID3D11DeviceContext* context, uint32_t indexCount);

	class OcclusionDepth
	{
	public:
		explicit OcclusionDepth(ID3D11DepthStencilView* depth);
		~OcclusionDepth();
		OcclusionDepth(const OcclusionDepth&) = delete;
		OcclusionDepth& operator=(const OcclusionDepth&) = delete;

	private:
		bool opened{};
		bool sampling{};
	};

	class OcclusionMaterial
	{
	public:
		OcclusionMaterial() = default;
		void Set(DepthOcclusion::Material material, const void* geometry = nullptr, uint32_t technique = 0,
			ID3D11Buffer* vertexBuffer = nullptr, ID3D11Buffer* indexBuffer = nullptr);
		~OcclusionMaterial();
		OcclusionMaterial(const OcclusionMaterial&) = delete;
		OcclusionMaterial& operator=(const OcclusionMaterial&) = delete;

	private:
		std::optional<DepthOcclusion::Dispatch> previous;
	};
	class Scope
	{
	public:
		explicit Scope(Stage stage);
		~Scope();
		Scope(const Scope&) = delete;
		Scope& operator=(const Scope&) = delete;

	private:
		Frame* frame{};
		uint32_t index{};
		bool full{};
		std::chrono::steady_clock::time_point started;
	};
}
