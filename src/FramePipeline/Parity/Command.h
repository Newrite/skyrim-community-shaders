#pragma once

#include "FramePipeline/Transport/ImmediateDepth.h"
#include "ReplayPolicy.h"

namespace FramePipeline::Parity
{
	using NativeDraw = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, INT);

	struct PhysicalLease
	{
		using Recheck = bool(*)(void*, ID3D11DeviceContext*, NativeDraw) noexcept;
		Recheck recheck{};
		void* authority{};

		[[nodiscard]] bool operator==(const PhysicalLease&) const noexcept = default;
	};

	struct PrivateDraw
	{
		ID3D11DeviceContext1* context{};
		ID3D11DepthStencilView* depth{};
		D3D11_VIEWPORT viewport{};
		Transport::GraphicsBaseline original;
		bool (*validateOutput)(const PrivateDraw&) noexcept{};
		PhysicalLease owner;
		NativeDraw native{};
		UINT expectedNativeDraws{}, expectedNativeIndices{};

		// Valid only during the synchronous callback. Safe while GpuPage binds its candidate VS.
		[[nodiscard]] bool Current() const noexcept
		{
			return context && native && validateOutput && owner.recheck &&
			       owner.recheck(owner.authority, context, native) && validateOutput(*this);
		}

		[[nodiscard]] bool SharesLease(PhysicalLease expected, const ID3D11DeviceContext* expectedContext,
			NativeDraw expectedDraw) const noexcept
		{
			return expected.recheck && owner == expected && context == expectedContext && native == expectedDraw;
		}
	};

	struct Result
	{
		bool issued{};
		bool restored{};
		bool accepted{};
	};

	struct CropProjection;
	struct PacketCrop;

	struct Candidate
	{
		Result (*issue)(void*, const PrivateDraw&) noexcept{};
		void* cookie{};
		// Attest the actual prepared command has no earlier-depth dependency and covers only this owner.
		bool depthIndependentSingleOwner{};
		const CropProjection* crop{}; // synchronous private use only
	};

	struct PacketComparison
	{
		ReplayResult (*reference)(void*, const PrivateDraw&) noexcept{};
		void* referenceState{};
		Result (*candidate)(void*, const PrivateDraw&) noexcept{};
		void* candidateState{};
		UINT ownerCount{}, indices{};
		// The prepared packet and native replay cover the same ordered owners, with culling disabled.
		bool exactUnculled{};
		const PacketCrop* crop{}; // synchronous private use only
	};
}
