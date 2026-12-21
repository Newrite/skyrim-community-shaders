#pragma once

#include "Hoist/ClipRows.h"
#include "PageUpload.h"
#include "RetirementTelemetry.h"
#include "Residency/GeometryAtlas.h"
#include "Transport/ImmediateDepth.h"
#include "Visibility/DepthPyramid.h"
#include "Visibility/Hierarchy/PageKernels.h"

namespace FramePipeline
{
	/** @brief All these entries are supplied on the original renderer thread under a held draw guard. */
	struct DrawScope
	{
		ID3D11DeviceContext1* context{};
		Transport::GraphicsBaseline original;
		Transport::ConstantWindow camera;
		bool (*validate)(void*) noexcept{};
		void* cookie{};
		bool verify{ true };
		bool (*canRepair)(void*) noexcept{};

		[[nodiscard]] bool Current() const noexcept { return context && validate && validate(cookie); }
	};

	struct VisibilityInput
	{
		Visibility::DrawEvidence draw;
		Word requested{};
		const Visibility::PyramidReceipt* pyramid{};
		ID3D11ShaderResourceView* view{};
	};

	enum class CommandStatus : Word
	{
		Unready, Scope, Allocation, Binding, Authority, Restoration, Dispatched, Issued, LostAfterIssue
	};

	struct CommandResult
	{
		CommandStatus status{};
		bool issued{}, restoreFailed{}, hoisted{}, hoistDispatch{}, restoredAfterFailure{}, preflightDenied{};
	};

	[[nodiscard]] inline CommandResult FinishDepth(Transport::ImmediateDepth& state, const DrawScope& scope,
		CommandStatus status, bool verify, bool issued = false) noexcept
	{
		if (state.Restore(verify))
			return { status, issued };
		const auto ownsRepair = [&] { return scope.canRepair && scope.canRepair(scope.cookie); };
		const bool repaired = ownsRepair() && state.RetryRestore() && ownsRepair();
		CommandResult result{ CommandStatus::Restoration, issued, !repaired };
		result.restoredAfterFailure = repaired;
		return result;
	}

	struct Kernels
	{
		Microsoft::WRL::ComPtr<ID3D11ComputeShader> select, scatter, scatter16, base, reduce, pair;
		Microsoft::WRL::ComPtr<ID3D11VertexShader> vertex;

		[[nodiscard]] bool Initialize(ID3D11Device* device, bool depth);
	};

	/** @brief One private set of writable GPU buffers. Reuse requires an EVENT on the same context. */
	class GpuPage
	{
	public:
		[[nodiscard]] bool Allocate(ID3D11Device* device);
		[[nodiscard]] bool AllocateHierarchy(ID3D11Device* device) noexcept;
		[[nodiscard]] CommandResult Prepare(const DrawScope& scope, const Kernels& programs,
			const Residency::Views& atlas, const ScenePlan& plan, const PageUpload& live,
			const VisibilityInput& visibility, Timeline::Ticket ticket, const Hoist::PageOption& hoist = {},
			const Visibility::Hierarchy::PageOption& hierarchy = {}) noexcept;
		[[nodiscard]] CommandResult Draw(const DrawScope& scope, const Kernels& programs,
			const Residency::Views& atlas, Timeline::Ticket ticket, Word offset, const Hoist::PageOption& hoist = {}) noexcept;
		[[nodiscard]] Visibility::Dispatch Selected() const noexcept { return selected; }
		[[nodiscard]] Visibility::Hierarchy::Selection SelectedHierarchy() const noexcept { return selectedHierarchy; }
		[[nodiscard]] Word UploadedBytes() const noexcept { return uploadedBytes; }
		[[nodiscard]] ID3D11Buffer* PreparedArguments(Timeline::Ticket ticket) const noexcept
		{
			return ticket && ready == ticket ? arguments.data.Get() : nullptr;
		}

	private:
		struct Buffer
		{
			Microsoft::WRL::ComPtr<ID3D11Buffer> data;
			Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> read;
			Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> write;
			bool Create(ID3D11Device* device, Word count, Word stride, UINT flags, UINT misc, const char* name);
		};
		Buffer controls, cull, bounds, ranges, worlds, instances, chunks, offsets, arguments, compact;
		Buffer packetRoots;
		std::unique_ptr<std::array<Visibility::Hierarchy::PacketRoot, kMaxInstances>> rootUpload;
		Hoist::ClipRowsPage clips;
		Timeline::Ticket ready{};
		Serial arena{};
		Word commandBytes{}, uploadedBytes{}, ownerCount{};
		Visibility::Dispatch selected{};
		Visibility::Hierarchy::Selection selectedHierarchy{};
	};

	/** @brief One producer, three retireable GPU pages. The CPU publication slots are independent. */
	class GpuPool
	{
	public:
		[[nodiscard]] bool Initialize(ID3D11Device* device, ID3D11DeviceContext1* context, bool depth);
		[[nodiscard]] bool Collect(Residency::Atlas& atlas, Timeline::Serial boundary) noexcept;
		[[nodiscard]] Timeline::Ticket Begin() noexcept;
		[[nodiscard]] bool Use(Timeline::Ticket ticket) noexcept;
		[[nodiscard]] GpuPage* Page(Timeline::Ticket ticket);
		[[nodiscard]] bool Seal(Timeline::Ticket ticket, Timeline::Serial boundary) noexcept;
		void StartOverlap(Timeline::Serial arm) noexcept
		{
			if (observeOverlap)
				overlap.Start(arm);
		}
		[[nodiscard]] const RetirementTelemetry::Counters* Overlap() const noexcept
		{
			return observeOverlap ? &overlap.Status() : nullptr;
		}
		[[nodiscard]] const Kernels& Programs() const noexcept { return programs; }
		[[nodiscard]] const Timeline& Schedule() const noexcept { return timeline; }

	private:
		Microsoft::WRL::ComPtr<ID3D11Device> device_;
		Microsoft::WRL::ComPtr<ID3D11DeviceContext1> context_;
		Kernels programs;
		Timeline timeline;
		RetirementTelemetry overlap;
		bool observeOverlap{};
		Timeline::Ticket current{};
		std::array<Microsoft::WRL::ComPtr<ID3D11Query>, Timeline::kSlots> events;
		std::array<std::unique_ptr<GpuPage>, Timeline::kSlots> pages;
		DWORD owner{};
	};
}
