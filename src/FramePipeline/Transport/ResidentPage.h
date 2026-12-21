#pragma once

#include "../GpuPage.h"
#include "OwnerDepth.h"

#include <span>

namespace FramePipeline::Transport
{
	enum class ResidentMode
	{
		NativePosition, ResidentPosition
	};

	struct ResidentBytecode
	{
		std::span<const unsigned char> select, native, resident;
	};

	struct ResidentKernels
	{
		Microsoft::WRL::ComPtr<ID3D11ComputeShader> select;
		Microsoft::WRL::ComPtr<ID3D11VertexShader> native, resident;
		Microsoft::WRL::ComPtr<ID3D11InputLayout> nativeLayout, residentLayout;

		[[nodiscard]] bool Initialize(ID3D11Device* device, const ResidentBytecode& code) noexcept;
	};

	/** @brief GPU page retired by the same ticket/event ring as GpuPage. */
	class ResidentPage
	{
	public:
		[[nodiscard]] bool Allocate(ID3D11Device* device) noexcept;
		[[nodiscard]] CommandResult Prepare(const DrawScope&, const ResidentKernels&, const Residency::Views&,
			const ScenePlan&, const PageUpload&, const VisibilityInput&, Timeline::Ticket, ResidentMode,
			const Hoist::PageOption& hoist = {}) noexcept;
		[[nodiscard]] CommandResult Draw(const DrawScope&, const ResidentKernels&, const Residency::Views&,
			const ScenePlan&, Timeline::Ticket, Word owner, OwnerDepth::NativeArguments native,
			const Hoist::PageOption& hoist = {}) noexcept;
		[[nodiscard]] Visibility::Dispatch Selected() const noexcept { return selected_; }
		[[nodiscard]] Word UploadedBytes() const noexcept { return uploadedBytes_; }
		[[nodiscard]] ID3D11Buffer* PreparedArguments(Timeline::Ticket ticket) const noexcept
		{
			return ticket && ready_ == ticket ? arguments_.Get() : nullptr;
		}

	private:
		using Buffer = Microsoft::WRL::ComPtr<ID3D11Buffer>;
		using SRV = Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>;
		using UAV = Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView>;

		[[nodiscard]] CommandResult Select(const DrawScope&, ID3D11ComputeShader*, const ScenePlan&,
			const PageUpload&, const VisibilityInput&, bool native, ID3D11UnorderedAccessView* clips) noexcept;

		Buffer controls_, visibility_, bounds_, worlds_, instances_, arguments_;
		Hoist::ClipRowsPage clips_;
		SRV boundsView_, worldsView_;
		UAV argumentView_;
		Microsoft::WRL::ComPtr<ID3D11DeviceContext1> context_;
		Microsoft::WRL::ComPtr<ID3D11Buffer> residentIndex_;
		SRV residentPosition_;
		const ScenePlan* plan_{};
		Timeline::Ticket ready_{};
		Visibility::Dispatch selected_{};
		Word uploadedBytes_{};
		ResidentMode mode_{ ResidentMode::NativePosition };
	};
}
