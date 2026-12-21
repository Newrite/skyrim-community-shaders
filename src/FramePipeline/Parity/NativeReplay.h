#pragma once

#include "Command.h"
#include "UtilityTrial/UtilityOracle.h"

#include <span>

namespace FramePipeline::Parity
{
	struct ReplayOwner
	{
		ID3D11InputLayout* layout{};
		ID3D11Buffer* vertex{};
		ID3D11Buffer* index{};
		UINT stride{}, count{};
		std::array<std::uint32_t, 16> world{};
	};

	struct ReplayRequest
	{
		std::span<const ReplayOwner> owners;
		utility_oracle::NativeIndexed native{};
		// Includes ReplayReady and the member's retained source/owner and common-state proof.
		// Called before the row is bound and again before drawing. The replay verifies effective IA/b2 itself.
		bool (*current)(void*, UINT member) noexcept{};
		void* authority{};
	};

	class NativeReplay
	{
	public:
		NativeReplay() = default;
		NativeReplay(const NativeReplay&) = delete;
		NativeReplay& operator=(const NativeReplay&) = delete;
		[[nodiscard]] bool Initialize(ID3D11DeviceContext1*) noexcept;
		// Called only for the paired Oracle's native scratch target while the controller owns the render lock.
		[[nodiscard]] ReplayResult Issue(const PrivateDraw&, const ReplayRequest&) noexcept;

	private:
		Microsoft::WRL::ComPtr<ID3D11DeviceContext1> context_;
		Microsoft::WRL::ComPtr<ID3D11Buffer> world_;
		DWORD owner_{};
	};
}
