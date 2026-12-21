#pragma once

#include "Owners/PrivateDepthRun.h"
#include "Parity/NativeReplay.h"
#include "Sources/StaticSources.h"
#include "UtilityTrial/Bindings.h"

namespace FramePipeline::Detail
{
	struct Authority;

	struct PacketPins
	{
		UtilityTrial::Binding binding;
		Sources::Snapshot source;
		Sources::DrawWitness witness;
		Microsoft::WRL::ComPtr<ID3D11RasterizerState> raster;
		Microsoft::WRL::ComPtr<ID3D11DepthStencilState> depth;
		Microsoft::WRL::ComPtr<ID3D11BlendState> blend;
	};

	struct PacketStatistics
	{
		Serial recorded{}, complete{}, rejected{}, comparisonRejected{};
		Word pendingOwners{}, pendingIndices{};
		utility_oracle::FullTarget::Extent pendingFull;
		Serial fullAttempts{}, fullVerified{}, fullNoCoverage{}, fullZeroCoverage{}, fullExtentDenied{}, fullPressureDenied{}, fullPressureCancelled{};
		bool allowFencedCancel{};
	};

	struct PacketBridge
	{
		using Collection = Owners::PrivateDepthRun<PacketPins>;
		Collection collection;
		Word next{ kMissing }, ordinal{}, nativeOrdinal{};
		Serial bucket{};

		[[nodiscard]] Word Expected(const RenderProxy& draw, Word actualOrdinal) const noexcept;
		void Reset() noexcept;
	};

	[[nodiscard]] bool PacketFullTargetRequested() noexcept;

	// True means this function already issued the one stock game command.
	[[nodiscard]] bool VerifyPacket(Authority&, const RenderProxy&, Word actualOrdinal) noexcept;
}
