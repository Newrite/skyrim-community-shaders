#pragma once

#include "RigidPlan.h"

struct ID3D11DeviceContext;

namespace FramePipeline::Lighting
{
	using FrameStampFn = SceneGeneration (*)() noexcept;
	using ResolveSourceFn = Residency::Slice (*)(const Sources::DrawWitness&) noexcept;

	struct Status
	{
		const char* state{};
		Serial worlds{}, published{}, noSlot{}, planHits{}, planMisses{};
		Serial setups{}, indexed{}, observed{}, exact{}, early{}, earlyConfirmed{}, packed{}, resident{}, unsupported{}, limited{};
	};

	[[nodiscard]] bool Requested() noexcept;
	[[nodiscard]] std::size_t Reserve() noexcept;
	[[nodiscard]] bool Install(FrameStampFn stamp, ResolveSourceFn source = nullptr) noexcept;
	[[nodiscard]] bool Start() noexcept;
	void Stop() noexcept;
	[[nodiscard]] Status GetStatus() noexcept;

	/** @brief Call only on the stock forwarding arm, with the original indexed caller address. */
	void ObserveIndexed(ID3D11DeviceContext*, const void* returnPC, Word count, Word first, std::int32_t base) noexcept;
}
