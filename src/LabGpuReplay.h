#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

struct ID3D11DeviceContext;
struct ID3D11ShaderResourceView;
namespace LabCulling { struct Frame; }

namespace LabGpuReplay
{
	struct DepthInput
	{
		const char* unavailableReason = nullptr;
		uint32_t viewportCount = 1, textureWidth = 0, textureHeight = 0;
		float x = 0, y = 0, width = 0, height = 0;
		float dynamicScaleX = 0, dynamicScaleY = 0;
	};

	struct Sample
	{
		uint32_t frame{};
		uint32_t cpuVisible{};
		uint32_t gpuVisible{};
		uint32_t invalidOutput{};
		bool usedDepth{};
		std::string depthStatus;
		std::vector<uint32_t> falseRejects;
	};

	struct Report
	{
		uint32_t framesRequested{};
		uint32_t groups{};
		uint32_t instances{};
		uint32_t missedSamples{};
		std::string error;
		std::string depthFile;
		std::vector<Sample> samples;
	};

	/// Queue a bounded diagnostic capture from another thread.
	bool Arm(std::filesystem::path manifest, std::filesystem::path shader, uint32_t frames = 4,
		float minimumPixels = 0.0f, bool saveDepth = false);

	bool Busy() noexcept;

	/// Poll on the render thread, once after trusted opaque depth is published on each
	/// eligible frame. The pass reads the supplied depth and leaves the engine draw list alone.
	void RunFrame(ID3D11DeviceContext*, const LabCulling::Frame&, ID3D11ShaderResourceView* finalDepth, const DepthInput& = {});

	/// Return the previous completed report from any thread.
	std::optional<Report> Read();
}
