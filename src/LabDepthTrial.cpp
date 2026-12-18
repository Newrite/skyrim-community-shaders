#include "LabDepthTrial.h"

#include "DepthOcclusionProbe.h"

#include <array>

namespace LabDepth
{
	bool EmptyScissorTrial::Arm(LabDepthPolicy::TrialMode requested, uint32_t frames, uint32_t spacing, uint32_t cap)
	{
		using LabDepthPolicy::TrialMode;
		if (mode != TrialMode::Disabled || (requested != TrialMode::Observe && requested != TrialMode::Omit) ||
			!frames || frames > 16 || spacing < 64 || !cap || cap > 8)
			return false;
		mode = requested;
		window = frames;
		elapsed = 0;
		stride = spacing;
		budget = cap;
		first = {};
		view = {};
		totals = {};
		return true;
	}

	void EmptyScissorTrial::AdvancePresent() noexcept
	{
		EndDepth();
		if (mode != LabDepthPolicy::TrialMode::Disabled && ++elapsed >= window)
			Cancel();
	}

	void EmptyScissorTrial::BeginDepth(ID3D11DeviceContext* immediate, ID3D11DepthStencilView* mainDepth,
		LabDepthPolicy::ViewStamp current, bool canonicalWorld, bool cutOrReset)
	{
		EndDepth();
		if (mode == LabDepthPolicy::TrialMode::Disabled)
			return;
		if (!current.Valid() || !canonicalWorld || cutOrReset || !immediate || !mainDepth ||
			immediate->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) {
			Cancel();
			return;
		}
		if (!first.Valid())
			first = current;
		if (current.viewRevision != first.viewRevision || current.targetGeneration != first.targetGeneration ||
			current.frame < first.frame || current.frame - first.frame >= window ||
			(view.Valid() && current.frame <= view.frame)) {
			Cancel();
			return;
		}
		view = current;
		context = immediate;
		dsv = mainDepth;
		ordinal = 0;
		inspected = 0;
		++totals.observedFrames;
		Microsoft::WRL::ComPtr<ID3D11Device> device;
		context->GetDevice(device.GetAddressOf());
		uavCount = device->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_1 ?
			D3D11_1_UAV_SLOT_COUNT : D3D11_PS_CS_UAV_REGISTER_COUNT;
	}

	bool EmptyScissorTrial::OmitDraw(ID3D11DeviceContext* immediate)
	{
		if (!context || immediate != context || inspected >= budget)
			return false;
		if (ordinal++ % stride != (view.frame - first.frame) % stride)
			return false;
		++inspected;
		++totals.inspected;

		// In the first trial only one bound viewport and one empty scissor are
		// accepted. A viewport/scissor that merely misses the estimated bounds
		// provides no proof here.
		UINT numViewports = 0;
		context->RSGetViewports(&numViewports, nullptr);
		UINT numScissors = 0;
		context->RSGetScissorRects(&numScissors, nullptr);
		if (numViewports != 1 || numScissors != 1)
			return false;

		Microsoft::WRL::ComPtr<ID3D11RasterizerState> raster;
		context->RSGetState(raster.GetAddressOf());
		if (!raster)
			return false;
		D3D11_RASTERIZER_DESC rasterDesc{};
		raster->GetDesc(&rasterDesc);
		D3D11_RECT rect{};
		context->RSGetScissorRects(&numScissors, &rect);
		const bool empty = rasterDesc.ScissorEnable && (rect.left >= rect.right || rect.top >= rect.bottom);
		if (!empty)
			return false;

		D3D11_COMPARISON_FUNC depthFunc{};
		if (DepthOcclusion::CheckVisibilityState(context, dsv, uavCount, depthFunc) != DepthOcclusion::Status::Pending)
			return false;
		++totals.certified;
		const bool omit = LabDepthPolicy::MayOmit(mode, true, true, true, true);
		totals.omitted += omit;
		return omit;
	}

	void EmptyScissorTrial::EndDepth() noexcept
	{
		context = nullptr;
		dsv = nullptr;
	}

	void EmptyScissorTrial::Cancel() noexcept
	{
		EndDepth();
		mode = LabDepthPolicy::TrialMode::Disabled;
	}
}
