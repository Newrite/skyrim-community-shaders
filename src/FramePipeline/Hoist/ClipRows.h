#pragma once

#include "../Transport/ImmediateDepth.h"
#include "Contract.h"

#include <array>

namespace FramePipeline
{
	struct DrawScope;
	struct CommandResult;
}

namespace FramePipeline::Hoist
{
	struct Kernels
	{
		Microsoft::WRL::ComPtr<ID3D11ComputeShader> prepare, residentSelect;
		std::array<std::array<Microsoft::WRL::ComPtr<ID3D11VertexShader>, 2>,
			static_cast<std::size_t>(VertexLayout::Count)> vertices;

		[[nodiscard]] bool Initialize(ID3D11Device* device) noexcept;
		[[nodiscard]] ID3D11VertexShader* Vertex(VertexLayout layout, Effect effect) const noexcept;
	};

	struct Input
	{
		Publication publication;
		ID3D11ShaderResourceView* worldRows{};
		ID3D11VertexShader* certifiedOriginal{};
	};

	struct PageOption
	{
		const Kernels* programs{};
		Publication publication;
		ID3D11VertexShader* certifiedOriginal{};

		[[nodiscard]] bool Admits(Timeline::Ticket ticket, std::uint32_t count) const noexcept
		{
			return programs && certifiedOriginal && publication.Valid() && publication.ticket == ticket &&
				publication.ownerCount == count && publication.effect == Effect::Ordinary;
		}

		[[nodiscard]] Input WithWorld(ID3D11ShaderResourceView* worlds) const noexcept
		{
			return { publication, worlds, certifiedOriginal };
		}
	};

	// One instance per existing GPU page. The caller marks the Timeline ticket
	// used before Prepare and never reuses or frees the page before retirement.
	// All calls belong to the same immediate-context owner and active DrawScope.
	class ClipRowsPage
	{
	public:
		[[nodiscard]] bool Allocate(ID3D11Device* device, std::uint32_t capacity, std::size_t slot) noexcept;
		[[nodiscard]] bool EnsureCapacity(const DrawScope&, std::uint32_t capacity, std::size_t slot) noexcept;
		void Invalidate() noexcept { ready_ = {}; }
		[[nodiscard]] CommandResult Prepare(const DrawScope&, const Kernels&, const Input&) noexcept;
		[[nodiscard]] bool BindForDraw(const DrawScope&, const Kernels&, const Input&, VertexLayout,
			Transport::DepthBindings&) const noexcept;

		// Optional fused selector contract. The callable must issue and restore the
		// audited selector with this exact UAV in u1 and signal success only after
		// all owner rows have been emitted and the UAV is unbound.
		using FusedSelector = CommandResult (*)(void*, ID3D11UnorderedAccessView*) noexcept;
		[[nodiscard]] CommandResult PrepareFused(const DrawScope&, const Input&,
			FusedSelector selector, void* cookie) noexcept;

	private:
		struct Ready
		{
			Input input{};
			Transport::ConstantWindow camera{};
		};

		[[nodiscard]] bool Authorize(const DrawScope&, const Input&) const noexcept;
		[[nodiscard]] bool Matches(const DrawScope&, const Input&) const noexcept;
		void Publish(const DrawScope&, const Input&) noexcept;

		Microsoft::WRL::ComPtr<ID3D11Device> device_;
		Microsoft::WRL::ComPtr<ID3D11DeviceContext1> context_;
		Microsoft::WRL::ComPtr<ID3D11Buffer> rows_, controls_;
		Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> read_;
		Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> write_;
		Ready ready_;
		std::uint32_t capacity_{};
		std::size_t slot_{};
	};
}
