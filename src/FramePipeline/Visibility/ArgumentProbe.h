#pragma once

#include "ArgumentPolicy.h"

#include <d3d11_1.h>
#include <wrl/client.h>

namespace FramePipeline::Visibility
{
	struct ArgumentAuthority
	{
		bool (*current)(void*, ID3D11DeviceContext1*) noexcept{};
		void* scope{};
	};

	struct PreparedArgs
	{
		ID3D11Buffer* source{};
		ArgumentMode mode{};
		const ScenePlan* plan{};
		const PageUpload* upload{};
		Word focusOwner{ kMissing };
		Timeline::Ticket ticket{};
		Serial frame{}, lastSuccessfulPresent{}, token{};
		Word effectiveFlags{};
		Serial planFrame{}, depthEpoch{};
		Word prepareOrdinal{};
	};

	enum class ArgumentPhase : Word { Idle, Pending, Ready, Invalid, Expired, Cancelled, Failed };
	enum class ArgumentReason : Word { None, Owner, Request, Policy, Source, Binding, Authority, Event, Map, Data, Deadline };

	struct ArgumentReport
	{
		ArgumentPhase phase{ ArgumentPhase::Idle };
		ArgumentReason reason{ ArgumentReason::None };
		ArgumentMode mode{};
		Timeline::Ticket ticket{};
		Serial frame{}, present{}, token{};
		Word effectiveFlags{}, copyBytes{}, usefulBytes{}, polls{};
		ArgumentTotals totals{};
		Serial planFrame{}, depthEpoch{};
		Word prepareOrdinal{};
	};

	// Bounded diagnostics only. The caller holds the certified native section for Enqueue and Poll.
	// A timed-out or cancelled transfer retains its resources until the EVENT retires.
	class ArgumentProbe
	{
	public:
		ArgumentProbe() = default;
		ArgumentProbe(const ArgumentProbe&) = delete;
		ArgumentProbe& operator=(const ArgumentProbe&) = delete;
		[[nodiscard]] bool Initialize(ID3D11DeviceContext1*) noexcept;
		[[nodiscard]] bool Enqueue(const PreparedArgs&, ArgumentAuthority) noexcept;
		void Poll(ID3D11DeviceContext1*, Serial successfulPresent, ArgumentAuthority) noexcept;
		void Cancel() noexcept;
		[[nodiscard]] const ArgumentReport& Status() const noexcept { return report_; }

	private:
		[[nodiscard]] bool Owner(ID3D11DeviceContext1*) const noexcept;
		[[nodiscard]] bool Reject(ArgumentReason) noexcept;
		Microsoft::WRL::ComPtr<ID3D11DeviceContext1> context_;
		Microsoft::WRL::ComPtr<ID3D11Device> device_;
		Microsoft::WRL::ComPtr<ID3D11Buffer> compact_, resident_;
		Microsoft::WRL::ComPtr<ID3D11Query> event_;
		ArgumentPolicy expected_;
		ArgumentReport report_;
		Serial lastPoll_{};
		DWORD owner_{};
		bool pending_{}, blocked_{};
	};
}
