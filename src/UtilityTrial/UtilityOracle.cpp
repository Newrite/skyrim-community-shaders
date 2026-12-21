#include "UtilityOracle.h"
#include "FramePipeline/Parity/Command.h"
#include "FramePipeline/Parity/ProjectedCrop.h"

#include <algorithm>
#include <array>
#include <memory>
#include <new>

namespace utility_oracle
{
	namespace
	{
		using Microsoft::WRL::ComPtr;
		constexpr UINT kWorldSlot = 63;

		template <class T, std::size_t N>
		bool ReleaseAndCheckEmpty(std::array<T*, N>& bindings) noexcept
		{
			bool empty = true;
			for (auto* binding : bindings) {
				if (binding) {
					empty = false;
					binding->Release();
				}
			}
			return empty;
		}

		bool ReadVertexBindings(ID3D11DeviceContext* ctx, ComPtr<ID3D11VertexShader>& vs,
			ComPtr<ID3D11ShaderResourceView>& slot63) noexcept
		{
			std::array<ID3D11ClassInstance*, D3D11_SHADER_MAX_INTERFACES> classes{};
			UINT classCount = static_cast<UINT>(classes.size());
			ctx->VSGetShader(&vs, classes.data(), &classCount);
			ctx->VSGetShaderResources(kWorldSlot, 1, &slot63);
			return ReleaseAndCheckEmpty(classes) && classCount == 0;
		}

		bool ReadOutputBindings(ID3D11DeviceContext* ctx, ComPtr<ID3D11DepthStencilView>& depth) noexcept
		{
			std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> rtvs{};
			ctx->OMGetRenderTargets(static_cast<UINT>(rtvs.size()), rtvs.data(), &depth);
			std::array<ID3D11UnorderedAccessView*, D3D11_1_UAV_SLOT_COUNT> omUavs{}, csUavs{};
			ctx->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0,
				static_cast<UINT>(omUavs.size()), omUavs.data());
			ctx->CSGetUnorderedAccessViews(0, static_cast<UINT>(csUavs.size()), csUavs.data());
			const bool noRt = ReleaseAndCheckEmpty(rtvs);
			const bool noOmUav = ReleaseAndCheckEmpty(omUavs);
			const bool noCsUav = ReleaseAndCheckEmpty(csUavs);
			return noRt && noOmUav && noCsUav;
		}

		bool ReadViewport(ID3D11DeviceContext* ctx, D3D11_VIEWPORT& viewport) noexcept
		{
			// A count of two also prevents a no-op getter from looking like
			// a successful single-viewport result.
			std::array<D3D11_VIEWPORT, 2> views{};
			UINT count = static_cast<UINT>(views.size());
			ctx->RSGetViewports(&count, views.data());
			if (count != 1)
				return false;
			viewport = views[0];
			return true;
		}

		Viewport ToViewport(const D3D11_VIEWPORT& viewport) noexcept
		{
			return { viewport.TopLeftX, viewport.TopLeftY, viewport.Width, viewport.Height,
				viewport.MinDepth, viewport.MaxDepth };
		}

		bool EffectiveBindings(ID3D11DeviceContext* ctx, ID3D11DepthStencilView* expectedDepth,
			const D3D11_VIEWPORT& expectedViewport, ID3D11VertexShader* expectedVS,
			ID3D11ShaderResourceView* expectedWorld) noexcept
		{
			ComPtr<ID3D11DepthStencilView> depth;
			ComPtr<ID3D11VertexShader> vs;
			ComPtr<ID3D11ShaderResourceView> world;
			D3D11_VIEWPORT viewport{};
			const bool outputs = ReadOutputBindings(ctx, depth);
			const bool vertex = ReadVertexBindings(ctx, vs, world);
			const bool oneViewport = ReadViewport(ctx, viewport);
			return MatchesBindings({ depth.Get(), vs.Get(), world.Get(), ToViewport(viewport),
					outputs, vertex, oneViewport },
				{ expectedDepth, expectedVS, expectedWorld, ToViewport(expectedViewport) });
		}

		bool SameOutput(ID3D11DeviceContext* ctx, ID3D11DepthStencilView* expectedDepth,
			const D3D11_VIEWPORT& expectedViewport) noexcept
		{
			ComPtr<ID3D11DepthStencilView> depth;
			D3D11_VIEWPORT viewport{};
			return ReadOutputBindings(ctx, depth) && depth.Get() == expectedDepth &&
			       ReadViewport(ctx, viewport) && ToViewport(viewport) == ToViewport(expectedViewport);
		}

		bool HasOnlyWorldBuffer(ID3D11Device* device, ID3D11ShaderResourceView* world) noexcept
		{
			if (!world)
				return false;
			ComPtr<ID3D11Device> actualDevice;
			world->GetDevice(&actualDevice);
			if (actualDevice.Get() != device)
				return false;
			D3D11_SHADER_RESOURCE_VIEW_DESC view{};
			world->GetDesc(&view);
			if (view.Format != DXGI_FORMAT_UNKNOWN || view.ViewDimension != D3D11_SRV_DIMENSION_BUFFER)
				return false;
			ComPtr<ID3D11Resource> resource;
			world->GetResource(&resource);
			ComPtr<ID3D11Buffer> buffer;
			if (!resource || FAILED(resource.As(&buffer)))
				return false;
			D3D11_BUFFER_DESC desc{};
			buffer->GetDesc(&desc);
			return desc.BindFlags == D3D11_BIND_SHADER_RESOURCE &&
			       desc.MiscFlags == D3D11_RESOURCE_MISC_BUFFER_STRUCTURED &&
			       desc.StructureByteStride == 64 &&
			       FitsWorldView(desc.ByteWidth, view.Buffer.FirstElement, view.Buffer.NumElements);
		}

		struct Live
		{
			ComPtr<ID3D11VertexShader> vs;
			ComPtr<ID3D11DepthStencilView> depth;
			D3D11_VIEWPORT viewport{};
			D3D11_TEXTURE2D_DESC target{};
			D3D11_CULL_MODE cull{ D3D11_CULL_BACK };
			bool ccwFront{};
		};

		Reason ReadLive(ID3D11DeviceContext* ctx, ID3D11VertexShader* expectedVS,
			ID3D11DepthStencilView* expectedDepth, UINT count, Live& live) noexcept
		{
			if (!ctx || !expectedVS || !expectedDepth || ctx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
				return Reason::Lease;
			ComPtr<ID3D11Device> device;
			ctx->GetDevice(&device);
			if (!device || device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_1)
				return Reason::Device;
			if (!AllowedCount(count, kMaxIndices))
				return Reason::DrawCount;

			ComPtr<ID3D11Predicate> predicate;
			BOOL condition{};
			ctx->GetPredication(&predicate, &condition);
			if (predicate)
				return Reason::Predication;
			std::array<ID3D11Buffer*, D3D11_SO_BUFFER_SLOT_COUNT> outputs{};
			ctx->SOGetTargets(static_cast<UINT>(outputs.size()), outputs.data());
			if (!ReleaseAndCheckEmpty(outputs))
				return Reason::StreamOutput;

			ComPtr<ID3D11PixelShader> ps;
			ComPtr<ID3D11GeometryShader> gs;
			ComPtr<ID3D11HullShader> hs;
			ComPtr<ID3D11DomainShader> ds;
			ComPtr<ID3D11ShaderResourceView> slot63;
			ctx->PSGetShader(&ps, nullptr, nullptr);
			ctx->GSGetShader(&gs, nullptr, nullptr);
			ctx->HSGetShader(&hs, nullptr, nullptr);
			ctx->DSGetShader(&ds, nullptr, nullptr);
			const bool unlinked = ReadVertexBindings(ctx, live.vs, slot63);
			if (live.vs.Get() != expectedVS || !unlinked || ps || gs || hs || ds || slot63)
				return Reason::ShaderStages;

			D3D11_PRIMITIVE_TOPOLOGY topology{};
			ctx->IAGetPrimitiveTopology(&topology);
			ComPtr<ID3D11InputLayout> layout;
			ComPtr<ID3D11Buffer> index;
			DXGI_FORMAT indexFormat{};
			UINT indexOffset{};
			ctx->IAGetInputLayout(&layout);
			ctx->IAGetIndexBuffer(&index, &indexFormat, &indexOffset);
			if (!layout || !index || indexOffset || topology != D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST ||
				(indexFormat != DXGI_FORMAT_R16_UINT && indexFormat != DXGI_FORMAT_R32_UINT))
				return Reason::Geometry;
			ComPtr<ID3D11Buffer> vertex;
			UINT stride{}, vertexOffset{};
			ctx->IAGetVertexBuffers(0, 1, &vertex, &stride, &vertexOffset);
			if (!vertex || stride < 16 || vertexOffset)
				return Reason::Geometry;
			D3D11_BUFFER_DESC indexDesc{}, vertexDesc{};
			index->GetDesc(&indexDesc);
			vertex->GetDesc(&vertexDesc);
			const UINT indexSize = indexFormat == DXGI_FORMAT_R16_UINT ? 2 : 4;
			if (count > indexDesc.ByteWidth / indexSize || vertexDesc.ByteWidth < stride ||
				!(indexDesc.BindFlags & D3D11_BIND_INDEX_BUFFER) ||
				!(vertexDesc.BindFlags & D3D11_BIND_VERTEX_BUFFER))
				return Reason::Geometry;

			if (!ReadOutputBindings(ctx, live.depth))
				return Reason::OutputTargets;
			if (live.depth.Get() != expectedDepth)
				return Reason::LiveDepth;
			D3D11_DEPTH_STENCIL_VIEW_DESC depthView{};
			live.depth->GetDesc(&depthView);
			if (depthView.Format != DXGI_FORMAT_D24_UNORM_S8_UINT || depthView.Flags ||
				depthView.ViewDimension != D3D11_DSV_DIMENSION_TEXTURE2D || depthView.Texture2D.MipSlice)
				return Reason::LiveDepth;
			ComPtr<ID3D11Resource> resource;
			live.depth->GetResource(&resource);
			ComPtr<ID3D11Texture2D> texture;
			if (!resource || FAILED(resource.As(&texture)))
				return Reason::LiveDepth;
			texture->GetDesc(&live.target);
			if (live.target.SampleDesc.Count != 1 || live.target.SampleDesc.Quality ||
				live.target.ArraySize != 1 || live.target.MipLevels != 1 ||
				(live.target.Format != DXGI_FORMAT_R24G8_TYPELESS &&
				 live.target.Format != DXGI_FORMAT_D24_UNORM_S8_UINT))
				return Reason::LiveDepth;

			ComPtr<ID3D11DepthStencilState> test;
			UINT stencil{};
			ctx->OMGetDepthStencilState(&test, &stencil);
			D3D11_DEPTH_STENCIL_DESC depth{};
			// A null state selects D3D11's LESS/WRITE_ALL/stencil-disabled defaults.
			if (test)
				test->GetDesc(&depth);
			else {
				depth.DepthEnable = TRUE;
				depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
				depth.DepthFunc = D3D11_COMPARISON_LESS;
			}
			if (!depth.DepthEnable || depth.DepthWriteMask != D3D11_DEPTH_WRITE_MASK_ALL ||
				depth.StencilEnable || (depth.DepthFunc != D3D11_COMPARISON_LESS &&
					depth.DepthFunc != D3D11_COMPARISON_LESS_EQUAL))
				return Reason::DepthState;
			ComPtr<ID3D11BlendState> blend;
			float blendFactor[4]{};
			UINT sampleMask{};
			ctx->OMGetBlendState(&blend, blendFactor, &sampleMask);
			D3D11_BLEND_DESC blendDesc{};
			if (blend)
				blend->GetDesc(&blendDesc);
			if (!(sampleMask & 1u) || blendDesc.AlphaToCoverageEnable)
				return Reason::DepthState;

			ComPtr<ID3D11RasterizerState> raster;
			ctx->RSGetState(&raster);
			if (raster) {
				D3D11_RASTERIZER_DESC desc{};
				raster->GetDesc(&desc);
				live.cull = desc.CullMode;
				live.ccwFront = desc.FrontCounterClockwise;
				if (desc.FillMode != D3D11_FILL_SOLID || desc.ScissorEnable)
					return Reason::RasterState;
				ComPtr<ID3D11RasterizerState1> raster1;
				D3D11_RASTERIZER_DESC1 desc1{};
				if (SUCCEEDED(raster.As(&raster1))) {
					raster1->GetDesc1(&desc1);
					if (desc1.ForcedSampleCount)
						return Reason::RasterState;
				}
				ComPtr<ID3D11RasterizerState2> raster2;
				D3D11_RASTERIZER_DESC2 desc2{};
				if (SUCCEEDED(raster.As(&raster2))) {
					raster2->GetDesc2(&desc2);
					if (desc2.ConservativeRaster != D3D11_CONSERVATIVE_RASTERIZATION_MODE_OFF)
						return Reason::RasterState;
				}
			}
			return ReadViewport(ctx, live.viewport) ? Reason::None : Reason::RasterState;
		}
	}

	bool Compatible(ID3D11DeviceContext* ctx, ID3D11VertexShader* originalShader,
		ID3D11DepthStencilView* liveDepth, UINT count) noexcept
	{
		return Inspect(ctx, originalShader, liveDepth, count) == Reason::None;
	}

	Reason Inspect(ID3D11DeviceContext* ctx, ID3D11VertexShader* originalShader,
		ID3D11DepthStencilView* liveDepth, UINT count) noexcept
	{
		Live live;
		return ReadLive(ctx, originalShader, liveDepth, count, live);
	}

	bool Probe::Owner(ID3D11DeviceContext* ctx) const noexcept
	{
		return ctx && ctx == owner.Get() && GetCurrentThreadId() == thread;
	}

	bool Probe::Deny(Reason reason) noexcept
	{
		++report.rejectedDraws;
		report.reason = reason;
		report.lastRejected = reason;
		return false;
	}

	namespace
	{
		[[nodiscard]] bool Exceeded(LARGE_INTEGER start, LARGE_INTEGER frequency, std::uint64_t micros) noexcept
		{
			LARGE_INTEGER now{};
			if (!start.QuadPart || frequency.QuadPart <= 0 || !QueryPerformanceCounter(&now) || now.QuadPart < start.QuadPart)
				return true;
			const auto budget = static_cast<std::uint64_t>(frequency.QuadPart) * micros / 1000000u;
			return static_cast<std::uint64_t>(now.QuadPart - start.QuadPart) >= budget;
		}
	}

	void Probe::ReleaseReusableFullTarget() noexcept
	{
		if (!encoding && !owner && reusableFull.Requested()) {
			reusableFull = {};
			reusableDevice.Reset();
			candidate = {};
			native = {};
		}
	}

	void Probe::Finish(Phase phase, Reason reason, bool reuseAfterPressure) noexcept
	{
		const bool full = report.ticket.fullTarget.Requested();
		const bool reuse = full && fullGpuReady && (phase == Phase::Verified || phase == Phase::NoCoverage || reuseAfterPressure);
		if (full && report.phase == Phase::AwaitingReadback && !fullGpuReady && event) {
			retiringFull = std::move(event);
			retiringOwner = owner;
		}
		report.phase = phase;
		report.reason = reason;
		event.Reset();
		if (reuse) {
			reusableFull = report.ticket.fullTarget;
			reusableDevice = device;
		} else {
			reusableFull = {};
			reusableDevice.Reset();
			candidate = {};
			native = {};
		}
		device.Reset();
		owner.Reset();
	}

	bool Probe::Arm(ID3D11DeviceContext* ctx, const Ticket& ticket) noexcept
	{
		const DWORD caller = GetCurrentThreadId();
		if ((thread && thread != caller) || encoding || owner)
			return false;
		report = {};
		report.ticket = ticket;
		const bool full = ticket.fullTarget.Requested();
		const auto pixels = full ? ticket.fullTarget.Pixels() : std::uint64_t{ ticket.side } * ticket.side;
		fullGpuReady = fullReadbackIdle = false;
		fullNoProgress = 0;
		if (full && fullUnsealed) {
			Finish(Phase::Failed, Reason::FramePressure);
			return false;
		}
		if (!ctx || !ticket.token || !ticket.frame || !ticket.sceneEpoch ||
			(full ? !ticket.fullTarget.Valid() : !ticket.side || ticket.side > kMaxSide) ||
			ticket.cursor >= kCursorCount || ticket.maxIndices < 3 || ticket.maxIndices > kMaxIndices ||
			!ticket.minCovered || ticket.minCovered > pixels || !ticket.readbackPresents ||
			ticket.readbackPresents > (full ? FullTarget::kReadbackPresents : kMaxPresents)) {
			Finish(Phase::Failed, Reason::BadTicket);
			return false;
		}
		if (retiringFull) {
			BOOL complete{};
			if (retiringOwner.Get() != ctx || ctx->GetData(retiringFull.Get(), &complete, sizeof(complete),
				D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK || !complete) {
				Finish(Phase::Failed, Reason::FramePressure);
				return false;
			}
			retiringFull.Reset();
			retiringOwner.Reset();
		}
		LARGE_INTEGER fullArmStart{};
		if (full && (!QueryPerformanceFrequency(&fullFrequency) || !QueryPerformanceCounter(&fullArmStart))) {
			Finish(Phase::Failed, Reason::FramePressure);
			return false;
		}
		ctx->GetDevice(&device);
		if (!device || ctx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE ||
			device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_1) {
			Finish(Phase::Failed, Reason::Device);
			return false;
		}

		const auto exact = [](ID3D11Texture2D* texture, const D3D11_TEXTURE2D_DESC& expected) noexcept {
			if (!texture)
				return false;
			D3D11_TEXTURE2D_DESC actual{};
			texture->GetDesc(&actual);
			return actual.Width == expected.Width && actual.Height == expected.Height &&
			       actual.MipLevels == expected.MipLevels && actual.ArraySize == expected.ArraySize &&
			       actual.Format == expected.Format && actual.SampleDesc.Count == expected.SampleDesc.Count &&
			       actual.SampleDesc.Quality == expected.SampleDesc.Quality && actual.Usage == expected.Usage &&
			       actual.BindFlags == expected.BindFlags && actual.CPUAccessFlags == expected.CPUAccessFlags &&
			       actual.MiscFlags == expected.MiscFlags;
		};
		const auto allocate = [&](Target& target, const D3D11_SUBRESOURCE_DATA* initial) {
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = full ? ticket.fullTarget.width : ticket.side;
			desc.Height = full ? ticket.fullTarget.height : ticket.side;
			desc.MipLevels = desc.ArraySize = 1;
			desc.Format = DXGI_FORMAT_R24G8_TYPELESS;
			desc.SampleDesc.Count = 1;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
			const auto renderResult = device->CreateTexture2D(&desc, initial, &target.depth);
			if (FAILED(renderResult) || (initial && (renderResult != S_OK || !exact(target.depth.Get(), desc))))
				return false;
			D3D11_DEPTH_STENCIL_VIEW_DESC view{};
			view.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
			view.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
			if (FAILED(device->CreateDepthStencilView(target.depth.Get(), &view, &target.view)))
				return false;
			desc.Usage = D3D11_USAGE_STAGING;
			desc.BindFlags = 0;
			desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			const auto stagingResult = device->CreateTexture2D(&desc, initial, &target.staging);
			return SUCCEEDED(stagingResult) && (!initial || (stagingResult == S_OK && exact(target.staging.Get(), desc)));
		};
		const bool reuse = full && reusableFull == ticket.fullTarget && reusableDevice.Get() == device.Get();
		if (!reuse) {
			native = {};
			candidate = {};
		}
		reusableFull = {};
		reusableDevice.Reset();
		// Zero stencil is outside every attempt tag. Initialize both copies
		// and both render targets before any clear, draw, or CopyResource.
		static_assert(sizeof(std::uint32_t) == 4 && FullTarget::kMaxSurfaceBytes / 4 <= 20ull * 1024 * 1024);
		static_assert(TagsForArm(0).native == 1 && TagsForArm(126).native == 127 && TagsForArm(127).candidate == 129);
		std::unique_ptr<std::uint32_t[]> cold;
		D3D11_SUBRESOURCE_DATA data{};
		if (full && !reuse) {
			const auto count = static_cast<std::size_t>(ticket.fullTarget.Pixels());
			cold.reset(new (std::nothrow) std::uint32_t[count]{});
			if (!cold) {
				Finish(Phase::Failed, Reason::Allocation);
				return false;
			}
			data = { cold.get(), ticket.fullTarget.width * 4u, static_cast<UINT>(count * 4u) };
		}
		const auto* initial = cold ? &data : nullptr;
		if (!reuse && (!allocate(native, initial) || !allocate(candidate, initial))) {
			Finish(Phase::Failed, Reason::Allocation);
			return false;
		}
		cold.reset();

		if (full) {
			const std::array textures{ native.depth.Get(), native.staging.Get(), candidate.depth.Get(), candidate.staging.Get() };
			for (auto it = textures.begin(); it != textures.end(); ++it) {
				if (!*it || std::find(textures.begin(), it, *it) != it) {
					Finish(Phase::Failed, Reason::Allocation);
					return false;
				}
			}
		}
		const D3D11_QUERY_DESC query{ D3D11_QUERY_EVENT, 0 };
		if (FAILED(device->CreateQuery(&query, &event))) {
			Finish(Phase::Failed, Reason::Allocation);
			return false;
		}
		if (full && Exceeded(fullArmStart, fullFrequency, 5000)) {
			// This cold allocation issued no GPU work. Retain the empty surfaces
			// for a later headroom-approved attempt instead of allocating them again.
			reusableFull = ticket.fullTarget;
			reusableDevice = device;
			event.Reset();
			device.Reset();
			report.phase = Phase::Failed;
			report.reason = Reason::FramePressure;
			return false;
		}
		owner = ctx;
		thread = caller;
		lastPolledPresent = ticket.lastSuccessfulPresent;
		report.clearTags = TagsForArm(++armSerial);
		report.phase = Phase::Armed;
		return true;
	}

	bool Probe::TryCompare(ID3D11DeviceContext* ctx, ID3D11VertexShader* variant,
		ID3D11ShaderResourceView* world, UINT count, const Lease& lease) noexcept
	{
		if (!Owner(ctx) || encoding || report.phase != Phase::Armed)
			return false;
		if (lease.frame != report.ticket.frame || lease.sceneEpoch != report.ticket.sceneEpoch)
			return Deny(Reason::FrameOrEpoch);
		if (!lease.draw || !lease.recheck)
			return Deny(Reason::Lease);
		if (!AllowedCount(count, report.ticket.maxIndices))
			return Deny(Reason::DrawCount);
		if (report.ticket.fullTarget.Requested())
			return Deny(Reason::BadTicket);
		if (!variant || variant == lease.originalShader)
			return Deny(Reason::ShaderStages);
		ComPtr<ID3D11Device> variantDevice;
		variant->GetDevice(&variantDevice);
		if (variantDevice.Get() != device.Get())
			return Deny(Reason::ShaderStages);
		if (!HasOnlyWorldBuffer(device.Get(), world))
			return Deny(Reason::WorldView);

		Live live;
		const auto reject = ReadLive(ctx, lease.originalShader, lease.liveDepth, count, live);
		if (reject != Reason::None)
			return Deny(reject);
		const auto& vp = live.viewport;
		if (!MakeRegion(ToViewport(vp),
			live.target.Width, live.target.Height, report.ticket.side, report.ticket.cursor, report.region))
			return Deny(Reason::Crop);

		const auto recheck = [&] { return lease.recheck(lease.authority, ctx, lease.draw); };
		const auto restored = [&] { return EffectiveBindings(ctx, live.depth.Get(), live.viewport, live.vs.Get(), nullptr); };
		encoding = true;
		if (!recheck()) {
			const bool untouched = restored();
			encoding = false;
			if (!untouched) {
				Deny(Reason::RestoreMismatch);
				Finish(Phase::Failed, Reason::RestoreMismatch);
				return false;
			}
			return Deny(Reason::Lease);
		}

		constexpr UINT clear = D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL;
		const auto& crop = report.region.shifted;
		const D3D11_VIEWPORT shifted{ crop.x, crop.y, crop.width, crop.height, crop.minDepth, crop.maxDepth };
		const auto bind = [&](bool useCandidate) {
			ctx->OMSetRenderTargets(0, nullptr, useCandidate ? candidate.view.Get() : native.view.Get());
			if (useCandidate) {
				ctx->VSSetShader(variant, nullptr, 0);
				ctx->VSSetShaderResources(kWorldSlot, 1, &world);
			}
		};
		const auto bound = [&](bool useCandidate) {
			return EffectiveBindings(ctx, useCandidate ? candidate.view.Get() : native.view.Get(),
				shifted, useCandidate ? variant : live.vs.Get(), useCandidate ? world : nullptr);
		};
		const auto draw = [&] {
			lease.draw(ctx, count, 0, 0);
			if (report.privateDraws == 0)
				++report.privateNativeDraws;
			else
				++report.privateCandidateDraws;
			++report.privateDraws;
			report.submittedIndices = count;
		};
		const auto restore = [&] {
			ID3D11ShaderResourceView* empty{};
			ctx->VSSetShaderResources(kWorldSlot, 1, &empty);
			ctx->VSSetShader(live.vs.Get(), nullptr, 0);
			ctx->OMSetRenderTargets(0, nullptr, live.depth.Get());
			ctx->RSSetViewports(1, &live.viewport);
		};

		ctx->ClearDepthStencilView(native.view.Get(), clear, 1.0f, report.clearTags.native);
		ctx->ClearDepthStencilView(candidate.view.Get(), clear, 1.0f, report.clearTags.candidate);
		ctx->RSSetViewports(1, &shifted);
		return FinishPair(ctx, RunPair(bind, bound, recheck, draw, restore, restored));
	}

	bool Probe::TryComparePage(ID3D11DeviceContext1* ctx, UINT count, const Lease& lease,
		const FramePipeline::Parity::Candidate* single, const FramePipeline::Parity::PacketComparison* packet) noexcept
	{
		using FramePipeline::Parity::PrivateDraw;
		using FramePipeline::Transport::detail::Snapshot;
		if (!Owner(ctx) || encoding || report.phase != Phase::Armed)
			return false;
		if (lease.frame != report.ticket.frame || lease.sceneEpoch != report.ticket.sceneEpoch)
			return Deny(Reason::FrameOrEpoch);
		if (!lease.draw || !lease.recheck)
			return Deny(Reason::Lease);
		if (!AllowedCount(count, report.ticket.maxIndices))
			return Deny(Reason::DrawCount);
		if (static_cast<bool>(single) == static_cast<bool>(packet) ||
			(single && (!single->issue || !single->depthIndependentSingleOwner)))
			return Deny(Reason::Candidate);
		if (packet && (!packet->reference || !packet->candidate || !packet->exactUnculled ||
			packet->ownerCount < 2 || packet->ownerCount > FramePipeline::Parity::MaxReplayOwners ||
			!AllowedCount(packet->indices, report.ticket.maxIndices) || packet->indices < count + 3 * (packet->ownerCount - 1)))
			return Deny(Reason::Candidate);

		Live live;
		const auto reject = ReadLive(ctx, lease.originalShader, lease.liveDepth, count, live);
		if (reject != Reason::None)
			return Deny(reject);
		const auto full = report.ticket.fullTarget;
		if (full.Requested()) {
			if (!packet || full != FullTarget::Extent{ live.target.Width, live.target.Height } ||
				!FullTarget::AdmitViewport(full, ToViewport(live.viewport)) ||
				!QueryPerformanceCounter(&fullSubmitStart))
				return Deny(Reason::Crop);
			report.fullTarget.extent = full;
			report.region.shifted = ToViewport(live.viewport);
		} else if (!MakeRegion(ToViewport(live.viewport), live.target.Width, live.target.Height,
			report.ticket.side, report.ticket.cursor, report.region)) {
			return Deny(Reason::Crop);
		}
		if (!full.Requested() && ((single && single->crop) || (packet && packet->crop))) {
			using FramePipeline::Parity::CullFace;
			const auto cull = live.cull == D3D11_CULL_FRONT ? CullFace::Front :
			                  live.cull == D3D11_CULL_BACK ? CullFace::Back : CullFace::None;
			ScreenPoint aim;
			Region region;
			const auto viewport = ToViewport(live.viewport);
			const auto width = live.target.Width, height = live.target.Height;
			const bool focused = single ?
				FramePipeline::Parity::ChooseCrop(*single->crop, viewport, width, height, cull, live.ccwFront, aim) :
				(packet->crop->owners.size() == packet->ownerCount &&
				 FramePipeline::Parity::ChooseCrop(*packet->crop, viewport, width, height, cull, live.ccwFront, aim));
			if (focused &&
			    MakeRegion(viewport, live.target.Width, live.target.Height, report.ticket.side, report.ticket.cursor, region, &aim))
				report.region = region;
		}
		Snapshot<ID3D11DeviceContext1> saved;
		if (!saved.CaptureGraphics(*ctx) || saved.vs.Get() != live.vs.Get() || !saved.layout ||
			!saved.indices || saved.vsInputs.slots[2])
			return Deny(Reason::BindingMismatch);

		const auto sameGraphics = [&] {
			Snapshot<ID3D11DeviceContext1> observed;
			return observed.CaptureGraphics(*ctx) && saved.SameGraphics(observed);
		};
		const auto recheck = [&] { return lease.recheck(lease.authority, ctx, lease.draw); };
		encoding = true;
		if (!recheck()) {
			const bool untouched = SameOutput(ctx, live.depth.Get(), live.viewport) && sameGraphics();
			encoding = false;
			if (untouched)
				return Deny(Reason::Lease);
			Deny(Reason::RestoreMismatch);
			Finish(Phase::Failed, Reason::RestoreMismatch);
			return false;
		}

		const auto& crop = report.region.shifted;
		const D3D11_VIEWPORT shifted{ crop.x, crop.y, crop.width, crop.height, crop.minDepth, crop.maxDepth };
		const auto privateDraw = [&](ID3D11DepthStencilView* depth) {
			return PrivateDraw{
				ctx, depth, shifted,
				{ saved.vs.Get(), saved.layout.Get(), saved.indices.Get(), saved.indexFormat, saved.indexOffset },
				[](const PrivateDraw& privateState) noexcept {
					return SameOutput(privateState.context, privateState.depth, privateState.viewport);
				},
				{ lease.recheck, lease.authority }, lease.draw,
				packet && depth == native.view.Get() ? packet->ownerCount : 0u,
				packet && depth == native.view.Get() ? packet->indices : 0u
			};
		};
		bool repairGraphics{};
		const auto bind = [&](bool useCandidate) {
			ctx->OMSetRenderTargets(0, nullptr, useCandidate ? candidate.view.Get() : native.view.Get());
		};
		const auto bound = [&](bool useCandidate) {
			const bool matching = sameGraphics();
			repairGraphics |= !matching;
			return matching && SameOutput(ctx, useCandidate ? candidate.view.Get() : native.view.Get(), shifted);
		};
		const auto draw = [&](bool useCandidate) {
			if (!useCandidate) {
				if (packet) {
					const auto state = privateDraw(native.view.Get());
					const auto result = packet->reference(packet->referenceState, state);
					report.privateDraws += result.draws;
					report.privateNativeDraws = result.draws;
					report.submittedIndices = result.indices;
					repairGraphics |= !sameGraphics();
					if (!result.restored)
						return PairOutcome::RestoreMismatch;
					if (repairGraphics)
						return PairOutcome::RestoreRecovered;
					if (!result.accepted || result.draws != packet->ownerCount || result.indices != packet->indices)
						return PairOutcome::CandidateRejected;
					return SameOutput(ctx, state.depth, state.viewport) ? PairOutcome::Ready : PairOutcome::BindingMismatch;
				}
				lease.draw(ctx, count, 0, 0);
				++report.privateDraws;
				++report.privateNativeDraws;
				report.submittedIndices = count;
				return PairOutcome::Ready;
			}
			const auto state = privateDraw(candidate.view.Get());
			const auto result = packet ? packet->candidate(packet->candidateState, state) : single->issue(single->cookie, state);
			report.privateDraws += result.issued;
			report.privateCandidateDraws += result.issued;
			repairGraphics |= !sameGraphics();
			if (!result.restored || repairGraphics)
				return PairOutcome::RestoreRecovered;
			if (!result.issued || !result.accepted)
				return PairOutcome::CandidateRejected;
			if (!SameOutput(ctx, state.depth, state.viewport))
				return PairOutcome::BindingMismatch;
			return PairOutcome::Ready;
		};
		const auto restore = [&] {
			ctx->OMSetRenderTargets(0, nullptr, live.depth.Get());
			ctx->RSSetViewports(1, &live.viewport);
			if (repairGraphics) {
				ctx->IASetInputLayout(saved.layout.Get());
				ctx->IASetIndexBuffer(saved.indices.Get(), saved.indexFormat, saved.indexOffset);
				ctx->VSSetShader(saved.vs.Get(), nullptr, 0);
				ctx->VSSetShaderResources(61, 3, saved.vsInputs.slots.data());
			}
		};
		const auto restored = [&] {
			const bool matching = sameGraphics();
			repairGraphics |= !matching;
			return matching && SameOutput(ctx, live.depth.Get(), live.viewport);
		};
		constexpr UINT clear = D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL;
		if (full.Requested())
			fullUnsealed = true;
		ctx->ClearDepthStencilView(native.view.Get(), clear, 1.0f, report.clearTags.native);
		ctx->ClearDepthStencilView(candidate.view.Get(), clear, 1.0f, report.clearTags.candidate);
		if (!full.Requested())
			ctx->RSSetViewports(1, &shifted);
		return FinishPair(ctx, RunVerifiedPair(bind, bound, recheck, draw, restore, restored));
	}

	bool Probe::FinishPair(ID3D11DeviceContext* ctx, PairOutcome outcome) noexcept
	{
		if (outcome != PairOutcome::Ready) {
			Reason reason = Reason::BindingMismatch;
			switch (outcome) {
			case PairOutcome::LeaseLost: reason = Reason::Lease; break;
			case PairOutcome::RestoreRecovered: reason = Reason::RestoreRecovered; break;
			case PairOutcome::RestoreMismatch: reason = Reason::RestoreMismatch; break;
			case PairOutcome::CandidateRejected: reason = Reason::Candidate; break;
			default: break;
			}
			encoding = false;
			Deny(reason);
			Finish(Phase::Failed, reason);
			return false;
		}
		ctx->CopyResource(native.staging.Get(), native.depth.Get());
		ctx->CopyResource(candidate.staging.Get(), candidate.depth.Get());
		ctx->End(event.Get());
		if (report.ticket.fullTarget.Requested())
			fullUnsealed = false;
		encoding = false;

		report.phase = Phase::AwaitingReadback;
		report.reason = Reason::None;
		report.privateCopies = 2;
		if (report.ticket.fullTarget.Requested() && Exceeded(fullSubmitStart, fullFrequency, 3000)) {
			Finish(Phase::Failed, Reason::FramePressure);
			return false;
		}
		return true;
	}

	void Probe::Poll(ID3D11DeviceContext* ctx, std::uint64_t serial, bool frameHeadroom) noexcept
	{
		if (!Owner(ctx) || encoding || serial <= lastPolledPresent)
			return;
		lastPolledPresent = serial;
		const auto elapsed = serial - report.ticket.lastSuccessfulPresent;
		if (report.phase == Phase::Armed || elapsed > report.ticket.readbackPresents) {
			Finish(Phase::Expired, Reason::Deadline);
			return;
		}
		if (report.phase != Phase::AwaitingReadback)
			return;
		const bool full = report.ticket.fullTarget.Requested();
		if (full && !frameHeadroom) {
			Finish(Phase::Failed, Reason::FramePressure);
			return;
		}
		LARGE_INTEGER pollStart{};
		if (full && !QueryPerformanceCounter(&pollStart)) {
			Finish(Phase::Failed, Reason::FramePressure);
			return;
		}
		++report.nonblockingPolls;
		fullReadbackIdle = false;
		BOOL complete{};
		const HRESULT ready = ctx->GetData(event.Get(), &complete, sizeof(complete), D3D11_ASYNC_GETDATA_DONOTFLUSH);
		fullGpuReady = full && ready == S_OK && complete;
		if (full && Exceeded(pollStart, fullFrequency, 1500)) {
			Finish(Phase::Failed, Reason::FramePressure);
			return;
		}
		if (ready == S_FALSE || (ready == S_OK && !complete)) {
			if (full && elapsed >= FullTarget::kEventPresents)
				Finish(Phase::Expired, Reason::Deadline);
			return;
		}
		if (ready != S_OK) {
			Finish(Phase::Failed, Reason::Readback);
			return;
		}

		D3D11_MAPPED_SUBRESOURCE left{}, right{};
		constexpr UINT flags = D3D11_MAP_FLAG_DO_NOT_WAIT;
		const HRESULT leftResult = ctx->Map(native.staging.Get(), 0, D3D11_MAP_READ, flags, &left);
		if (FAILED(leftResult)) {
			if (leftResult != DXGI_ERROR_WAS_STILL_DRAWING)
				Finish(Phase::Failed, Reason::Readback);
			return;
		}
		const HRESULT rightResult = ctx->Map(candidate.staging.Get(), 0, D3D11_MAP_READ, flags, &right);
		if (FAILED(rightResult)) {
			ctx->Unmap(native.staging.Get(), 0);
			if (rightResult != DXGI_ERROR_WAS_STILL_DRAWING)
				Finish(Phase::Failed, Reason::Readback);
			return;
		}
		Verdict verdict = Verdict::Invalid;
		bool partial{};
		if (full) {
			auto& rectangle = report.fullTarget;
			const auto before = rectangle.rows;
			const auto limit = (std::min)(rectangle.extent.height, rectangle.rows + FullTarget::kRowsPerPoll);
			bool valid = true;
			while (rectangle.rows < limit && !Exceeded(pollStart, fullFrequency, 350)) {
				const auto rows = (std::min)(FullTarget::kRowsPerClockCheck, limit - rectangle.rows);
				if (!FullTarget::CompareRows(rectangle, report.pixels, report.clearTags,
					left.pData, left.RowPitch, right.pData, right.RowPitch, rows)) {
					valid = false;
					break;
				}
			}
			partial = valid && !rectangle.Complete();
			fullNoProgress = rectangle.rows == before ? fullNoProgress + 1 : 0;
			if (valid && !partial)
				verdict = FullTarget::Grade(rectangle, report.pixels, report.ticket.minCovered);
		} else {
			verdict = Compare(left.pData, left.RowPitch, right.pData, right.RowPitch,
				report.ticket.side, report.ticket.minCovered, report.pixels, report.clearTags);
		}
		ctx->Unmap(candidate.staging.Get(), 0);
		ctx->Unmap(native.staging.Get(), 0);
		if (full && (fullNoProgress >= 3 || Exceeded(pollStart, fullFrequency, 1500))) {
			Finish(Phase::Failed, Reason::FramePressure);
			return;
		}
		if (partial) {
			// Both read mappings were successfully opened and are now closed.
			fullReadbackIdle = fullGpuReady;
			return;
		}
		switch (verdict) {
		case Verdict::Verified:
			Finish(Phase::Verified);
			break;
		case Verdict::Mismatch:
			Finish(Phase::Mismatch);
			break;
		case Verdict::NoCoverage:
			Finish(Phase::NoCoverage);
			break;
		default:
			Finish(Phase::Failed, Reason::Readback);
			break;
		}
	}

	bool Probe::CancelFencedFullPressure(ID3D11DeviceContext* ctx, std::uint64_t serial) noexcept
	{
		const auto& full = report.fullTarget;
		const auto& ticket = report.ticket;
		if (!Owner(ctx) || encoding || report.phase != Phase::AwaitingReadback || report.reason != Reason::None ||
		    fullUnsealed || !fullGpuReady || !fullReadbackIdle || !event || report.privateCopies != 2 ||
		    serial <= lastPolledPresent || serial - ticket.lastSuccessfulPresent > ticket.readbackPresents ||
		    !full.extent.Valid() || full.extent != ticket.fullTarget || !full.rows || full.rows >= full.extent.height ||
		    full.pixels != full.rows * full.extent.width || report.pixels.nativeCovered > full.pixels ||
		    FullTarget::HasMismatch(report.pixels))
			return false;
		// The completed attempt-specific EVENT follows both copies. Keep its now-idle
		// surfaces for Arm's exact device/extent check and a fresh clear/copy/query.
		Finish(Phase::Cancelled, Reason::FramePressure, true);
		return true;
	}

	void Probe::Cancel() noexcept
	{
		if (thread == GetCurrentThreadId() && owner && !encoding)
			Finish(Phase::Cancelled);
	}

	const char* Name(Phase phase) noexcept
	{
		switch (phase) {
		case Phase::Idle: return "idle";
		case Phase::Armed: return "armed";
		case Phase::AwaitingReadback: return "awaiting_readback";
		case Phase::Verified: return "verified";
		case Phase::Mismatch: return "mismatch";
		case Phase::NoCoverage: return "no_coverage";
		case Phase::Expired: return "expired";
		case Phase::Cancelled: return "cancelled";
		case Phase::Failed: return "failed";
		}
		return "invalid";
	}

	const char* Name(Reason reason) noexcept
	{
		switch (reason) {
		case Reason::None: return "none";
		case Reason::BadTicket: return "bad_ticket";
		case Reason::Device: return "device";
		case Reason::Allocation: return "allocation";
		case Reason::FrameOrEpoch: return "frame_or_epoch";
		case Reason::Lease: return "lease";
		case Reason::DrawCount: return "draw_count";
		case Reason::Geometry: return "geometry";
		case Reason::ShaderStages: return "shader_stages";
		case Reason::WorldView: return "world_view";
		case Reason::Predication: return "predication";
		case Reason::StreamOutput: return "stream_output";
		case Reason::OutputTargets: return "output_targets";
		case Reason::LiveDepth: return "live_depth";
		case Reason::DepthState: return "depth_state";
		case Reason::RasterState: return "raster_state";
		case Reason::Crop: return "crop";
		case Reason::Readback: return "readback";
		case Reason::BindingMismatch: return "binding_mismatch";
		case Reason::RestoreRecovered: return "restore_recovered";
		case Reason::RestoreMismatch: return "restore_mismatch";
		case Reason::Deadline: return "deadline";
		case Reason::Candidate: return "candidate";
		case Reason::FramePressure: return "frame_pressure";
		}
		return "invalid";
	}
}
