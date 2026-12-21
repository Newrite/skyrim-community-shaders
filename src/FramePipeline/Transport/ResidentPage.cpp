#include "ResidentPage.h"

#include "Utils/D3D.h"

namespace FramePipeline::Transport
{
	namespace
	{
		using Microsoft::WRL::ComPtr;

		struct Controls
		{
			Word owners, nativeIndices, reserved[2]{};
		};
		static_assert(sizeof(Controls) == 16 && sizeof(OwnerDepth::Arguments) == ScenePlan::kArgumentBytes);
		static_assert(offsetof(InstanceRecord, firstPosition) == 0 && offsetof(InstanceRecord, world) == sizeof(Word));
		static_assert(kMaxInstances <= OwnerDepth::kMaxRows);

		bool AllocateBuffer(ID3D11Device* device, Word bytes, UINT flags, UINT misc, UINT stride,
			ComPtr<ID3D11Buffer>& buffer, const char* name)
		{
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth = bytes;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = flags;
			desc.MiscFlags = misc;
			desc.StructureByteStride = stride;
			if (FAILED(device->CreateBuffer(&desc, nullptr, buffer.GetAddressOf())))
				return false;
			Util::SetResourceName(buffer.Get(), "FramePipeline::%s", name);
			return true;
		}

		bool View(ID3D11Device* device, ID3D11Buffer* buffer, ComPtr<ID3D11ShaderResourceView>& view)
		{
			D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
			desc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			desc.Buffer.NumElements = kMaxInstances;
			return SUCCEEDED(device->CreateShaderResourceView(buffer, &desc, view.GetAddressOf()));
		}

		template <class T>
		Word Upload(ID3D11DeviceContext1& context, ID3D11Buffer* target, const T* first, Word count) noexcept
		{
			const auto bytes = static_cast<Word>(count * sizeof(T));
			const D3D11_BOX range{ 0, 0, 0, bytes, 1, 1 };
			context.UpdateSubresource(target, 0, &range, first, 0, 0);
			return bytes;
		}
	}

	bool ResidentKernels::Initialize(ID3D11Device* device, const ResidentBytecode& code) noexcept
	{
		if (!device || select || code.select.empty() || code.native.empty() || code.resident.empty())
			return false;
		ResidentKernels next;
		if (FAILED(device->CreateComputeShader(code.select.data(), code.select.size(), nullptr, next.select.GetAddressOf())) ||
		    FAILED(device->CreateVertexShader(code.native.data(), code.native.size(), nullptr, next.native.GetAddressOf())) ||
		    FAILED(device->CreateVertexShader(code.resident.data(), code.resident.size(), nullptr, next.resident.GetAddressOf())) ||
		    FAILED(OwnerDepth::CreateLayout(device, OwnerDepth::IndexSource::Native, code.native, next.nativeLayout.GetAddressOf())) ||
		    FAILED(OwnerDepth::CreateLayout(device, OwnerDepth::IndexSource::Resident, code.resident, next.residentLayout.GetAddressOf())))
			return false;
		Util::SetResourceName(next.select.Get(), "FramePipeline::SelectOwners");
		Util::SetResourceName(next.native.Get(), "FramePipeline::NativePosition");
		Util::SetResourceName(next.resident.Get(), "FramePipeline::ResidentPosition");
		*this = std::move(next);
		return true;
	}

	bool ResidentPage::Allocate(ID3D11Device* device) noexcept
	{
		if (!device || controls_)
			return false;
		constexpr UINT cb = D3D11_BIND_CONSTANT_BUFFER;
		constexpr UINT srv = D3D11_BIND_SHADER_RESOURCE;
		constexpr UINT structured = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		constexpr UINT rawArguments = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS | D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
		ResidentPage next;
		if (!AllocateBuffer(device, sizeof(Controls), cb, 0, 0, next.controls_, "Resident controls") ||
		    !AllocateBuffer(device, sizeof(Visibility::Constants), cb, 0, 0, next.visibility_, "Resident visibility") ||
		    !AllocateBuffer(device, kMaxInstances * sizeof(Residency::Bound), srv, structured,
		        sizeof(Residency::Bound), next.bounds_, "Resident bounds") ||
		    !AllocateBuffer(device, kMaxInstances * sizeof(World), srv, structured, sizeof(World), next.worlds_, "Resident worlds") ||
		    !AllocateBuffer(device, kMaxInstances * sizeof(InstanceRecord), D3D11_BIND_VERTEX_BUFFER, 0, 0,
		        next.instances_, "Resident IA owner rows") ||
		    !AllocateBuffer(device, OwnerDepth::ArgumentOffset(kMaxInstances), D3D11_BIND_UNORDERED_ACCESS,
		        rawArguments, 0, next.arguments_, "Resident arguments") ||
		    !View(device, next.bounds_.Get(), next.boundsView_) || !View(device, next.worlds_.Get(), next.worldsView_))
			return false;
		D3D11_UNORDERED_ACCESS_VIEW_DESC view{};
		view.Format = DXGI_FORMAT_R32_TYPELESS;
		view.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		view.Buffer.NumElements = OwnerDepth::ArgumentOffset(kMaxInstances) / sizeof(Word);
		view.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
		if (FAILED(device->CreateUnorderedAccessView(next.arguments_.Get(), &view, next.argumentView_.GetAddressOf())))
			return false;
		*this = std::move(next);
		return true;
	}

	CommandResult ResidentPage::Prepare(const DrawScope& scope, const ResidentKernels& kernels, const Residency::Views& atlas,
		const ScenePlan& plan, const PageUpload& live, const VisibilityInput& visibility, Timeline::Ticket ticket,
		ResidentMode mode, const Hoist::PageOption& hoist) noexcept
	{
		ready_ = {};
		clips_.Invalidate();
		selected_ = {};
		uploadedBytes_ = 0;
		const auto rows = plan.size.instances;
		const bool native = mode == ResidentMode::NativePosition;
		if (!ticket || !controls_ || !kernels.select || !live.available || !live.AvailableFor(plan) || live.available > rows ||
		    !rows || rows > kMaxInstances || !scope.camera.buffer || !atlas.arena ||
		    atlas.arena != plan.stamp.arena || (!native && (!atlas.residentIndex || !atlas.positions)))
			return { CommandStatus::Unready };

		CommandResult result;
		if (!visibility.requested && !visibility.view && hoist.Admits(ticket, rows) &&
			hoist.programs->residentSelect && clips_.EnsureCapacity(scope, kMaxInstances, ticket.slot)) {
			auto dispatch = [&](ID3D11UnorderedAccessView* output) noexcept {
				return Select(scope, hoist.programs->residentSelect.Get(), plan, live, visibility, native, output);
			};
			result = clips_.PrepareFused(scope, hoist.WithWorld(worldsView_.Get()),
				[](void* call, ID3D11UnorderedAccessView* output) noexcept {
					return (*static_cast<decltype(dispatch)*>(call))(output);
				}, &dispatch);
			if (result.restoreFailed || result.restoredAfterFailure)
				return result;
			if (!scope.Current())
				return { CommandStatus::Authority };
			result.hoisted = result.status == CommandStatus::Dispatched;
		}
		if (!result.hoisted)
			result = Select(scope, kernels.select.Get(), plan, live, visibility, native, nullptr);
		if (result.status != CommandStatus::Dispatched || result.restoreFailed)
			return result;
		if (!scope.Current())
			return { CommandStatus::Authority };

		context_ = scope.context;
		residentIndex_ = native ? nullptr : atlas.residentIndex;
		residentPosition_ = native ? nullptr : atlas.positions;
		plan_ = &plan;
		mode_ = mode;
		ready_ = ticket;
		return result;
	}

	CommandResult ResidentPage::Select(const DrawScope& scope, ID3D11ComputeShader* selector,
		const ScenePlan& plan, const PageUpload& live, const VisibilityInput& visibility, bool native,
		ID3D11UnorderedAccessView* clipOutput) noexcept
	{
		auto* c = scope.context;
		ImmediateDepth state;
		if (!scope.Current() || !state.Begin(c, scope.original.shader, &scope.original))
			return { CommandStatus::Scope };

		const auto rows = plan.size.instances;
		const Controls controls{ rows, static_cast<Word>(native) };
		c->UpdateSubresource(controls_.Get(), 0, nullptr, &controls, 0, 0);
		uploadedBytes_ += sizeof(Controls);
		uploadedBytes_ += Upload(*c, bounds_.Get(), live.BoundsFor(plan).data(), rows);
		uploadedBytes_ += Upload(*c, worlds_.Get(), live.WorldsFor(plan).data(), rows);
		uploadedBytes_ += Upload(*c, instances_.Get(), plan.instances.data(), rows);

		const ComputeBindings choose{ selector,
			{ boundsView_.Get(), nullptr, nullptr, visibility.view }, worldsView_.Get(),
			{ controls_.Get(), clipOutput ? nullptr : visibility_.Get() }, { argumentView_.Get(), clipOutput } };
		if (!state.Select(choose, scope.camera))
			return FinishDepth(state, scope, CommandStatus::Binding, scope.verify);
		ComPtr<ID3D11ShaderResourceView> actual;
		if (visibility.view)
			c->CSGetShaderResources(3, 1, actual.GetAddressOf());
		selected_ = Visibility::BuildDispatch(visibility.requested, visibility.draw, visibility.pyramid, actual.Get());
		if (actual.Get() != visibility.view || ((clipOutput || scope.verify) && !state.MatchesCompute(choose, scope.camera)))
			return FinishDepth(state, scope, CommandStatus::Binding, true);

		if (!clipOutput) {
			c->UpdateSubresource(visibility_.Get(), 0, nullptr, &selected_.constants, 0, 0);
			uploadedBytes_ += sizeof(Visibility::Constants);
		}
		if (!scope.Current())
			return FinishDepth(state, scope, CommandStatus::Authority, true);
		c->Dispatch(OwnerDepth::DispatchCount(rows), 1, 1);
		return FinishDepth(state, scope, CommandStatus::Dispatched, scope.verify);
	}

	CommandResult ResidentPage::Draw(const DrawScope& scope, const ResidentKernels& kernels, const Residency::Views& atlas,
		const ScenePlan& plan, Timeline::Ticket ticket, Word owner, OwnerDepth::NativeArguments native,
		const Hoist::PageOption& hoist) noexcept
	{
		const bool physical = mode_ == ResidentMode::NativePosition;
		if (!ticket || ticket != ready_ || scope.context != context_.Get() || &plan != plan_ ||
		    atlas.arena != plan.stamp.arena || owner >= plan.size.instances ||
		    (!physical && (atlas.residentIndex != residentIndex_.Get() || atlas.positions != residentPosition_.Get())))
			return { CommandStatus::Unready };

		// The controller already qualified this row against the current draw
		// and the retained PageUpload receipt. Keep the actual native draw span.
		const auto count = plan.bounds[owner].count;
		if (!count || native.count != count || native.first || native.base ||
		    scope.original.format != DXGI_FORMAT_R16_UINT || scope.original.offset)
			return { CommandStatus::Unready };
		ImmediateDepth state;
		if (!scope.Current())
			return { .status = CommandStatus::Scope, .preflightDenied = true };
		if (!state.BeginDrawOnly(scope.context, scope.original.shader, &scope.original))
			return { CommandStatus::Scope };
		DepthBindings bind{
			physical ? kernels.native.Get() : kernels.resident.Get(),
			{ physical ? nullptr : residentPosition_.Get(), nullptr, worldsView_.Get() },
			physical ? nullptr : residentIndex_.Get(), DXGI_FORMAT_R16_UINT,
			physical ? kernels.nativeLayout.Get() : kernels.residentLayout.Get(),
			instances_.Get(), sizeof(InstanceRecord), physical
		};
		const auto layout = physical ? Hoist::VertexLayout::NativeOwner : Hoist::VertexLayout::ResidentOwner;
		const bool hoisted = hoist.Admits(ticket, plan.size.instances) &&
			clips_.BindForDraw(scope, *hoist.programs, hoist.WithWorld(worldsView_.Get()), layout, bind);
		if (!state.BindDraw(bind) || (scope.verify && !state.MatchesDraw(bind)))
			return FinishDepth(state, scope, CommandStatus::Binding, true);
		if (!scope.Current())
			return FinishDepth(state, scope, CommandStatus::Authority, true);
		scope.context->DrawIndexedInstancedIndirect(arguments_.Get(), OwnerDepth::ArgumentOffset(owner));
		auto result = FinishDepth(state, scope, CommandStatus::Issued, scope.verify, true);
		result.hoisted = hoisted;
		if (!result.restoreFailed && !scope.Current())
			result.status = CommandStatus::LostAfterIssue;
		return result;
	}
}
