#pragma once

#include "UtilityOraclePolicy.h"
#include "FullTarget.h"

#include <d3d11_3.h>
#include <wrl/client.h>

namespace FramePipeline::Parity
{
	struct Candidate;
	struct PacketComparison;
}

namespace utility_oracle
{
	enum class Phase
	{
		Idle, Armed, AwaitingReadback, Verified, Mismatch, NoCoverage,
		Expired, Cancelled, Failed
	};

	enum class Reason
	{
		None, BadTicket, Device, Allocation, FrameOrEpoch,
		Lease, DrawCount, Geometry, ShaderStages, WorldView, Predication, StreamOutput,
		OutputTargets, LiveDepth, DepthState, RasterState, Crop, Readback,
		BindingMismatch, RestoreRecovered, RestoreMismatch, Deadline, Candidate, FramePressure
	};

	struct Ticket
	{
		std::uint64_t token{};
		std::uint64_t frame{};
		std::uint64_t sceneEpoch{};
		std::uint64_t lastSuccessfulPresent{};
		UINT side{ 256 };
		UINT cursor{};
		UINT maxIndices{ 12288 };
		UINT minCovered{ 8 };
		UINT readbackPresents{ 12 };
		FullTarget::Extent fullTarget;
	};

	using NativeIndexed = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, INT);
	using Recheck = bool(*)(void*, ID3D11DeviceContext*, NativeIndexed) noexcept;

	struct Lease
	{
		std::uint64_t frame{};
		std::uint64_t sceneEpoch{};
		ID3D11VertexShader* originalShader{};
		ID3D11DepthStencilView* liveDepth{};
		NativeIndexed draw{};
		Recheck recheck{};
		void* authority{};
	};

	struct Report
	{
		Ticket ticket{};
		Phase phase{ Phase::Idle };
		Reason reason{ Reason::None };
		Reason lastRejected{ Reason::None };
		std::uint32_t rejectedDraws{};
		std::uint32_t privateDraws{};
		std::uint32_t privateCopies{};
		std::uint32_t nonblockingPolls{};
		std::uint32_t submittedIndices{};
		std::uint32_t privateNativeDraws{}, privateCandidateDraws{};
		Region region{};
		ClearTags clearTags{};
		Comparison pixels{};
		FullTarget::Report fullTarget;
	};

	class Probe
	{
	public:
		Probe() = default;
		Probe(const Probe&) = delete;
		Probe& operator=(const Probe&) = delete;

		// Native owner only. Set up before the target draw, with no pending trial.
		bool Arm(ID3D11DeviceContext*, const Ticket&) noexcept;

		// The caller holds a query/transport lease across this entire method and
		// still encodes the game's own draw once. b2/b12 and shader provenance are
		// the caller's responsibility. The reduced call only accepts DrawIndexed(N,0,0).
		bool TryCompare(ID3D11DeviceContext*, ID3D11VertexShader* variant,
			ID3D11ShaderResourceView* world, UINT count, const Lease&) noexcept;

		bool TryComparePage(ID3D11DeviceContext1*, UINT count, const Lease&,
			const FramePipeline::Parity::Candidate* single, const FramePipeline::Parity::PacketComparison* packet = nullptr) noexcept;

		// Call on each real successful main Present with a monotonically increasing
		// serial. Reject TEST, foreign, or failed Presents at the integration point.
		void Poll(ID3D11DeviceContext*, std::uint64_t successfulPresentSerial, bool frameHeadroom = true) noexcept;
		[[nodiscard]] bool CancelFencedFullPressure(ID3D11DeviceContext*, std::uint64_t successfulPresentSerial) noexcept;
		void ReleaseReusableFullTarget() noexcept;
		void Cancel() noexcept;
		[[nodiscard]] const Report& Status() const noexcept { return report; }

	private:
		struct Target
		{
			Microsoft::WRL::ComPtr<ID3D11Texture2D> depth;
			Microsoft::WRL::ComPtr<ID3D11DepthStencilView> view;
			Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
		};

		bool Owner(ID3D11DeviceContext*) const noexcept;
		bool Deny(Reason) noexcept;
		void Finish(Phase, Reason = Reason::None, bool reuseAfterPressure = false) noexcept;
		bool FinishPair(ID3D11DeviceContext*, PairOutcome) noexcept;

		Report report;
		Target native;
		Target candidate;
		Microsoft::WRL::ComPtr<ID3D11DeviceContext> owner;
		Microsoft::WRL::ComPtr<ID3D11Device> device;
		Microsoft::WRL::ComPtr<ID3D11Query> event;
		DWORD thread{};
		std::uint64_t lastPolledPresent{};
		std::uint64_t armSerial{};
		bool encoding{};
		FullTarget::Extent reusableFull;
		Microsoft::WRL::ComPtr<ID3D11Device> reusableDevice;
		Microsoft::WRL::ComPtr<ID3D11Query> retiringFull;
		Microsoft::WRL::ComPtr<ID3D11DeviceContext> retiringOwner;
		LARGE_INTEGER fullFrequency{}, fullSubmitStart{};
		std::uint32_t fullNoProgress{};
		bool fullGpuReady{}, fullUnsealed{}, fullReadbackIdle{};
	};

	const char* Name(Phase) noexcept;
	const char* Name(Reason) noexcept;
	// Side-effect-free state admission for the same narrow draw domain.
	// The caller still proves exact shaders and constants and holds the lease.
	bool Compatible(ID3D11DeviceContext*, ID3D11VertexShader* originalShader,
		ID3D11DepthStencilView* liveDepth, UINT count) noexcept;
	Reason Inspect(ID3D11DeviceContext*, ID3D11VertexShader* originalShader,
		ID3D11DepthStencilView* liveDepth, UINT count) noexcept;
}
