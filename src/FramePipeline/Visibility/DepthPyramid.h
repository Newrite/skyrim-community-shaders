#pragma once

#include "PyramidSchedule.h"

#include <d3d11_1.h>
#include <wrl/client.h>

namespace FramePipeline::Visibility
{
	enum class DepthFamily : Word { D24S8, D32, D32S8 };
	enum class BuildStatus : Word
	{
		NotReady, WrongOwner, Authority, Resource, MissingSource, Budget, State, Stale, Binding, RestoreFailed, Reused, Built
	};

	struct PyramidKernels
	{
		ID3D11ComputeShader* base{};
		ID3D11ComputeShader* reduce{};
		ID3D11ComputeShader* reducePair{};
	};

	struct DepthAuthority
	{
		bool (*current)(void*, const ViewStamp&) noexcept{};
		void* state{};
	};

	struct BuildRequest
	{
		ViewStamp stamp;
		ID3D11DepthStencilView* target{};
		// Optional distinct source with the same physical format and exact cut.
		// Null requests a private copy of the currently bound target.
		ID3D11ShaderResourceView* earlierCopy{};
		std::uint64_t lastOccluderOrdinal{}, firstConsumerOrdinal{};
		DepthDirection direction{};
		bool physicalSamples{};
		DepthAuthority authority;
	};

	struct BuildResult
	{
		PyramidReceipt receipt{};
		BuildStatus status{ BuildStatus::NotReady };
		Word dispatches{};
		bool copied{};
	};

	/// Immediate-owner resource. A receipt can only be used while this object still holds it.
	class DepthPyramid
	{
	public:
		DepthPyramid() = default;
		DepthPyramid(const DepthPyramid&) = delete;
		DepthPyramid& operator=(const DepthPyramid&) = delete;

		/// Hold the preverified embedded kernels on the certified native immediate context.
		[[nodiscard]] bool Initialize(ID3D11DeviceContext1* a_context, const PyramidKernels& a_kernels) noexcept;

		/// Reserve the private textures and mip views outside the draw/producer cut.
		[[nodiscard]] bool Prepare(Extent a_depthExtent, DepthFamily a_family, bool a_privateCopy = true,
			std::uint64_t a_byteCap = 64u * 1024u * 1024u) noexcept;

		/// Issue at a verified earlier producer cut under the caller's held native proof.
		/// One new attempt per frame by default. Later compatible consumers reuse the earlier result.
		[[nodiscard]] BuildResult Build(const BuildRequest& a_request, Word a_frameBudget = 1) noexcept;

		/// Revalidate serial and stamp immediately before an adapter binds the borrowed t3.
		[[nodiscard]] ID3D11ShaderResourceView* Borrow(const PyramidReceipt& a_receipt) const noexcept;

		/// Owner-side invalidation on a clear, a lost target/phase, or an incompatible context transition.
		void Invalidate() noexcept;

		/// Release on the renderer owner after the coordinator stops publishing receipts.
		void Close() noexcept;

	private:
		template <class T>
		using Ref = Microsoft::WRL::ComPtr<T>;
		struct Resources
		{
			Ref<ID3D11Texture2D> copy, texture;
			Ref<ID3D11ShaderResourceView> copyRead, read;
			std::array<Ref<ID3D11ShaderResourceView>, MaxPyramidMips> mipRead;
			std::array<Ref<ID3D11UnorderedAccessView>, MaxPyramidMips> mipWrite;
			Extent extent;
			PyramidShape shape;
			DepthFamily family{ DepthFamily::D24S8 };
		};

		[[nodiscard]] bool Owner() const noexcept;
		Ref<ID3D11DeviceContext1> context_;
		Ref<ID3D11Device> device_;
		Ref<ID3D11ComputeShader> base_, reduce_, reducePair_;
		Ref<ID3D11Buffer> constants_;
		Resources resources_;
		Ref<ID3D11ShaderResourceView> source_;
		Ref<ID3D11DepthStencilView> target_;
		PyramidReceipt published_;
		DWORD owner_{};
		std::uint64_t serial_{}, budgetFrame_{};
		Word attempts_{};
		bool failedRestore_{}, busy_{};
	};
}
