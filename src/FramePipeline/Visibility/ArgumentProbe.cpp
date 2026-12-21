#include "ArgumentProbe.h"

#include "Utils/D3D.h"

namespace FramePipeline::Visibility
{
	namespace
	{
		using Microsoft::WRL::ComPtr;
		constexpr Serial Deadline = 12;

		bool NotBound(ID3D11DeviceContext1& context, ID3D11Buffer* source) noexcept
		{
			// These are the argument producer's only output slots. The private page
			// allocator and same-ticket coordinator exclude all other aliases.
			ID3D11UnorderedAccessView* views[2]{};
			context.CSGetUnorderedAccessViews(0, 2, views);
			bool free = true;
			for (auto* view : views) {
				if (view) {
					ComPtr<ID3D11Resource> res;
					view->GetResource(res.GetAddressOf());
					free &= res && res.Get() != static_cast<ID3D11Resource*>(source);
					view->Release();
				}
			}
			return free;
		}
	}

	bool ArgumentProbe::Initialize(ID3D11DeviceContext1* context) noexcept
	{
		if (context_ || !context || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
			return false;
		ComPtr<ID3D11Device> device;
		context->GetDevice(device.GetAddressOf());
		if (!device)
			return false;
		const auto allocate = [&](UINT bytes, ID3D11Buffer** out) {
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth = bytes;
			desc.Usage = D3D11_USAGE_STAGING;
			desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			return device->CreateBuffer(&desc, nullptr, out) == S_OK && *out;
		};
		ComPtr<ID3D11Buffer> compact, resident;
		ComPtr<ID3D11Query> event;
		const D3D11_QUERY_DESC query{ D3D11_QUERY_EVENT, 0 };
		if (!allocate(CompactArgumentBytes, compact.GetAddressOf()) || !allocate(ResidentArgumentBytes, resident.GetAddressOf()) ||
			device->CreateQuery(&query, event.GetAddressOf()) != S_OK || !event)
			return false;
		Util::SetResourceName(compact.Get(), "FramePipeline::Compact Argument Staging");
		Util::SetResourceName(resident.Get(), "FramePipeline::Resident Argument Staging");
		Util::SetResourceName(event.Get(), "FramePipeline::Argument Readback EVENT");
		context_ = context;
		device_ = std::move(device);
		compact_ = std::move(compact);
		resident_ = std::move(resident);
		event_ = std::move(event);
		owner_ = GetCurrentThreadId();
		return true;
	}

	bool ArgumentProbe::Owner(ID3D11DeviceContext1* context) const noexcept
	{
		return context && context == context_.Get() && owner_ == GetCurrentThreadId();
	}

	bool ArgumentProbe::Reject(ArgumentReason reason) noexcept
	{
		report_.phase = ArgumentPhase::Failed;
		report_.reason = reason;
		return false;
	}

	bool ArgumentProbe::Enqueue(const PreparedArgs& request, ArgumentAuthority authority) noexcept
	{
		auto* context = context_.Get();
		if (!Owner(context) || pending_ || blocked_)
			return false;
		report_ = {};
		report_.mode = request.mode;
		report_.ticket = request.ticket;
		report_.frame = request.frame;
		report_.present = request.lastSuccessfulPresent;
		report_.token = request.token;
		report_.effectiveFlags = request.effectiveFlags;
		report_.planFrame = request.planFrame;
		report_.depthEpoch = request.depthEpoch;
		report_.prepareOrdinal = request.prepareOrdinal;
		if (!request.source || !request.plan || !request.upload || !request.ticket || !request.frame || !request.token ||
			request.lastSuccessfulPresent < lastPoll_ || !authority.current || !authority.scope)
			return Reject(ArgumentReason::Request);
		if (!authority.current(authority.scope, context))
			return Reject(ArgumentReason::Authority);
		const auto& suffix = request.suffix;
		if (suffix.token && (suffix.token != request.token || suffix.frame != request.frame ||
		    suffix.planFrame != request.planFrame || suffix.depthEpoch != request.depthEpoch ||
		    suffix.ticket != request.ticket.serial || suffix.cut != request.prepareOrdinal ||
		    !IsSuffixSelection(suffix.flags, request.effectiveFlags)))
			return Reject(ArgumentReason::Request);
		if (!expected_.Capture(*request.plan, *request.upload, request.mode, request.focusOwner, request.effectiveFlags, request.suffix))
			return Reject(ArgumentReason::Policy);

		const bool compact = request.mode == ArgumentMode::Compact;
		const Word bytes = compact ? CompactArgumentBytes : ResidentArgumentBytes;
		ComPtr<ID3D11Device> sourceDevice;
		D3D11_BUFFER_DESC source{};
		request.source->GetDevice(sourceDevice.GetAddressOf());
		request.source->GetDesc(&source);
		constexpr UINT misc = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS | D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
		if (sourceDevice.Get() != device_.Get() || source.ByteWidth != bytes || source.Usage != D3D11_USAGE_DEFAULT ||
			source.BindFlags != D3D11_BIND_UNORDERED_ACCESS || source.MiscFlags != misc || source.CPUAccessFlags ||
			source.StructureByteStride || expected_.ArgumentBytes() > bytes)
			return Reject(ArgumentReason::Source);
		if (!NotBound(*context, request.source))
			return Reject(ArgumentReason::Binding);
		if (!authority.current(authority.scope, context))
			return Reject(ArgumentReason::Authority);

		context->CopyResource(compact ? compact_.Get() : resident_.Get(), request.source);
		context->End(event_.Get());
		pending_ = true;
		lastPoll_ = request.lastSuccessfulPresent;
		report_.copyBytes = bytes;
		report_.usefulBytes = expected_.ArgumentBytes();
		if (!authority.current(authority.scope, context))
			return Reject(ArgumentReason::Authority);
		report_.phase = ArgumentPhase::Pending;
		return true;
	}

	void ArgumentProbe::Poll(ID3D11DeviceContext1* context, Serial present, ArgumentAuthority authority) noexcept
	{
		if (!Owner(context) || !pending_ || blocked_ || present <= lastPoll_)
			return;
		if (report_.phase == ArgumentPhase::Pending && present - report_.present > Deadline) {
			report_.phase = ArgumentPhase::Expired;
			report_.reason = ArgumentReason::Deadline;
		}
		if (!authority.current || !authority.scope || !authority.current(authority.scope, context))
			return;
		lastPoll_ = present;
		++report_.polls;
		BOOL done{};
		const HRESULT event = context->GetData(event_.Get(), &done, sizeof(done), D3D11_ASYNC_GETDATA_DONOTFLUSH);
		if (event == S_FALSE || (event == S_OK && !done))
			return;
		if (event != S_OK) {
			blocked_ = true;
			(void)Reject(ArgumentReason::Event);
			return;
		}
		if (report_.phase != ArgumentPhase::Pending) {
			pending_ = false;
			return;
		}

		auto* staging = report_.mode == ArgumentMode::Compact ? compact_.Get() : resident_.Get();
		D3D11_MAPPED_SUBRESOURCE mapped{};
		const HRESULT map = context->Map(staging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
		if (map == DXGI_ERROR_WAS_STILL_DRAWING)
			return;
		pending_ = false;
		if (map != S_OK) {
			(void)Reject(ArgumentReason::Map);
			return;
		}
		const bool valid = mapped.pData && expected_.Inspect(
			{ static_cast<const std::byte*>(mapped.pData), report_.usefulBytes }, report_.totals);
		context->Unmap(staging, 0);
		if (!authority.current(authority.scope, context)) {
			report_.totals = {};
			(void)Reject(ArgumentReason::Authority);
			return;
		}
		report_.phase = valid ? ArgumentPhase::Ready : ArgumentPhase::Invalid;
		report_.reason = valid ? ArgumentReason::None : ArgumentReason::Data;
	}

	void ArgumentProbe::Cancel() noexcept
	{
		if (Owner(context_.Get()) && report_.phase == ArgumentPhase::Pending)
			report_.phase = ArgumentPhase::Cancelled;
	}
}
