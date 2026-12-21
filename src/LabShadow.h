#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <vector>
#include "ShadowLab.h"

struct ID3D11DeviceContext;

namespace LabShadow
{
	// Arm and Read can be called from a control thread. All other calls
	// belong to the thread issuing draws on the immediate context.
	bool Arm(uint32_t frames, bool activity = false);
	bool Capturing() noexcept;
	bool Busy() noexcept;
	void BeginFrame(ID3D11DeviceContext* context);
	void EndFrame();
	void TagPrimaryPresent(uint64_t serial, uint64_t scene, uint64_t qpc, bool eligible) noexcept;

	struct MapState
	{
		std::array<float, 16> lightTransform;
		std::array<int32_t, 4> viewport;
		uint32_t unitsPerTexel;
		bool clear;
	};

	struct Activity
	{
		uint64_t iaVertices{}, iaPrimitives{}, vs{}, ps{}, cs{};
	};

	struct Sample
	{
		uint32_t cascade;
		double cpuMs;
		std::optional<double> gpuMs;
		std::optional<Activity> activity;
		std::optional<MapState> map;
	};

	struct Frame
	{
		uint32_t number{};
		uint64_t presentSerial{}, scene{}, presentQpc{};
		bool eligible{};
		uint32_t omittedScopes{};
		bool noQuerySlot{};
		bool invalidGpu{};
		std::vector<Sample> scopes;
	};

	struct Report
	{
		uint32_t requestedFrames{};
		uint32_t captureId{};
		bool queryFailure{};
		bool activityRequested{};
		std::vector<Frame> frames;
	};

	// Returns the last completed capture, including frames with zero calls.
	std::optional<Report> Read();

	class Scope
	{
	public:
		explicit Scope(uint32_t cascade, const MapState* map = nullptr, const void* descriptorTransform = nullptr);
		~Scope();
		Scope(const Scope&) = delete;
		Scope& operator=(const Scope&) = delete;

	private:
		std::optional<ShadowLab::Scope> trace;
		std::optional<uint32_t> previous;
		int32_t sampleIndex = -1;
	};

	std::optional<uint32_t> CurrentCascade() noexcept;
}
