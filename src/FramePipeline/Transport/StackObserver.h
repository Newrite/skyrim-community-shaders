#pragma once

#include <array>
#include <cstdint>
#include <limits>
#include <span>

struct ID3D11Device;
struct ID3D11DeviceContext;

namespace FramePipeline::Transport::StackObserver
{
	enum class Stage : unsigned { Factory, Provider, Renderer, Utility, Present, Evaluate, Count };
	constexpr auto kStageCount = static_cast<unsigned>(Stage::Count);
	constexpr auto kUnknownResult = (std::numeric_limits<std::int32_t>::min)();

	inline constexpr std::array kDeviceSlots{ 0u, 1u, 2u, 3u, 7u, 11u, 40u };
	inline constexpr std::array kContextSlots{
		0u, 1u, 2u, 3u, 7u, 12u, 18u, 27u, 28u, 33u, 34u, 39u, 41u, 46u, 47u, 58u,
		74u, 76u, 79u, 80u, 89u, 112u
	};
	inline constexpr std::array kWaterSlots{ 12u, 27u, 28u };

	struct Wrapper
	{
		unsigned slot{};
		const void* hook{};
		const void* predecessor{};
	};

	enum class Finding : unsigned { Missing, SampledNative, SampledWater, FactoryEndpoint, Object,
		DeviceEndpoint, ContextEndpoint, WaterChain, ProviderResult, Profile };

	struct Profile
	{
		bool streamlineD3D11{};
		bool frameGenerationConfigured{};
		bool frameGenerationActive{};
		bool interopActive{};

		[[nodiscard]] bool Candidate() const noexcept
		{
			return streamlineD3D11 && !frameGenerationConfigured && !frameGenerationActive && !interopActive;
		}
	};

	struct Row
	{
		Finding finding{};
		unsigned slot{};
		std::int32_t providerResult{ kUnknownResult };
		unsigned waterInlineMask{};
	};

	struct Report
	{
		std::array<Row, kStageCount> stages{};
		[[nodiscard]] bool StockWaterReached() const noexcept
		{
			const auto has = [this](Stage stage, Finding finding) {
				return stages[static_cast<unsigned>(stage)].finding == finding;
			};
			return has(Stage::Factory, Finding::SampledNative) && has(Stage::Provider, Finding::SampledNative) &&
			       has(Stage::Renderer, Finding::SampledWater) && has(Stage::Utility, Finding::SampledWater) &&
			       has(Stage::Evaluate, Finding::SampledWater) &&
			       stages[static_cast<unsigned>(Stage::Evaluate)].providerResult == 0;
		}
	};

	void Configure(bool enabled) noexcept;
	[[nodiscard]] bool Enabled() noexcept;
	[[nodiscard]] bool Needs(Stage stage) noexcept;
	void Factory(const void* nativeFactory, ID3D11Device* device, ID3D11DeviceContext* context, Profile profile) noexcept;
	void BeforeWaterHook(ID3D11DeviceContext* context, unsigned slot) noexcept;
	void AfterWaterHook(ID3D11DeviceContext* context, Wrapper wrapper) noexcept;
	void Observe(Stage stage, ID3D11Device* device, ID3D11DeviceContext* context,
		Profile profile, std::span<const Wrapper> waters = {}, std::int32_t providerResult = kUnknownResult) noexcept;
	[[nodiscard]] Report Read() noexcept;
}
