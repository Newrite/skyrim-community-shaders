#include "DepthPyramid.h"

#include <limits>
#include <utility>

namespace Util
{
	void SetResourceName(ID3D11DeviceChild*, const char*, ...);
}

namespace FramePipeline::Visibility
{
	namespace
	{
		template <class T>
		using Ref = Microsoft::WRL::ComPtr<T>;

		struct Family
		{
			DXGI_FORMAT texture{}, target{}, sampled{};
			DepthFormat format{};
			Word bytes{};
		};

		Family Describe(DepthFamily a_family) noexcept
		{
			switch (a_family) {
			case DepthFamily::D24S8:
				return { DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_R24_UNORM_X8_TYPELESS,
					DepthFormat::D24Unorm, 4 };
			case DepthFamily::D32:
				return { DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_R32_FLOAT, DepthFormat::D32Float, 4 };
			case DepthFamily::D32S8:
				return { DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_D32_FLOAT_S8X24_UINT, DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS,
					DepthFormat::D32Float, 8 };
			}
			return {};
		}

		bool SameDevice(ID3D11DeviceChild* a_child, ID3D11Device* a_owner) noexcept
		{
			if (!a_child)
				return false;
			Ref<ID3D11Device> actual;
			a_child->GetDevice(actual.GetAddressOf());
			return actual.Get() == a_owner;
		}

		bool MatchTexture(ID3D11Resource* a_resource, Extent a_size, const Family& a_format, bool a_target) noexcept
		{
			if (!a_resource)
				return false;
			Ref<ID3D11Texture2D> texture;
			if (FAILED(a_resource->QueryInterface(IID_PPV_ARGS(texture.GetAddressOf()))))
				return false;
			D3D11_TEXTURE2D_DESC desc{};
			texture->GetDesc(&desc);
			return desc.Width == a_size.width && desc.Height == a_size.height && desc.MipLevels == 1 && desc.ArraySize == 1 &&
			       desc.SampleDesc.Count == 1 && !desc.SampleDesc.Quality && desc.Usage == D3D11_USAGE_DEFAULT &&
			       !desc.CPUAccessFlags && !desc.MiscFlags &&
			       (desc.Format == a_format.texture || (a_target && desc.Format == a_format.target)) &&
			       (desc.BindFlags & (a_target ? D3D11_BIND_DEPTH_STENCIL : D3D11_BIND_SHADER_RESOURCE));
		}

		bool MatchesPrivateTexture(ID3D11Device* a_device, ID3D11Texture2D* a_texture,
			const D3D11_TEXTURE2D_DESC& a_expected) noexcept
		{
			if (!SameDevice(a_texture, a_device))
				return false;
			D3D11_TEXTURE2D_DESC actual{};
			a_texture->GetDesc(&actual);
			return actual.Width == a_expected.Width && actual.Height == a_expected.Height &&
			       actual.MipLevels == a_expected.MipLevels && actual.ArraySize == a_expected.ArraySize &&
			       actual.Format == a_expected.Format && actual.SampleDesc.Count == a_expected.SampleDesc.Count &&
			       actual.SampleDesc.Quality == a_expected.SampleDesc.Quality && actual.Usage == a_expected.Usage &&
			       actual.BindFlags == a_expected.BindFlags && actual.CPUAccessFlags == a_expected.CPUAccessFlags &&
			       actual.MiscFlags == a_expected.MiscFlags;
		}

		bool UsesPrivateTexture(ID3D11Device* a_device, ID3D11View* a_view, ID3D11Texture2D* a_texture) noexcept
		{
			if (!SameDevice(a_view, a_device))
				return false;
			Ref<ID3D11Resource> resource;
			a_view->GetResource(resource.GetAddressOf());
			return resource.Get() == a_texture;
		}

		bool CreateRead(ID3D11Device* a_device, ID3D11Texture2D* a_texture, DXGI_FORMAT a_format,
			Word a_mip, Word a_mips, ID3D11ShaderResourceView** a_result) noexcept
		{
			D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
			desc.Format = a_format;
			desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			desc.Texture2D = { a_mip, a_mips };
			if (a_device->CreateShaderResourceView(a_texture, &desc, a_result) != S_OK ||
			    !UsesPrivateTexture(a_device, *a_result, a_texture))
				return false;
			D3D11_SHADER_RESOURCE_VIEW_DESC actual{};
			(*a_result)->GetDesc(&actual);
			return actual.Format == a_format && actual.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D &&
			       actual.Texture2D.MostDetailedMip == a_mip && actual.Texture2D.MipLevels == a_mips;
		}

		template <class T, std::size_t N>
		struct Slots
		{
			std::array<T*, N> values{};
			~Slots()
			{
				for (auto* object : values)
					if (object)
						object->Release();
			}
			bool Empty() const noexcept
			{
				for (auto* object : values)
					if (object)
						return false;
				return true;
			}
		};

		bool Alias(ID3D11View* a_view, ID3D11Resource* a_resource) noexcept
		{
			if (!a_view || !a_resource)
				return false;
			Ref<ID3D11Resource> actual;
			a_view->GetResource(actual.GetAddressOf());
			return actual.Get() == a_resource;
		}

		constexpr std::array<UINT, 2> preserveCounts{ UINT(-1), UINT(-1) };
		struct Adapter
		{
			ID3D11DeviceContext1& context;
			const BuildRequest& request;
			const BuildConstants& constants;
			const PyramidKernels& kernels;
			const std::array<Ref<ID3D11ShaderResourceView>, MaxPyramidMips>& read;
			const std::array<Ref<ID3D11UnorderedAccessView>, MaxPyramidMips>& write;
			ID3D11ShaderResourceView* source;
			ID3D11Buffer* cb;
			ID3D11Texture2D* copy;
			ID3D11Texture2D* pyramid;
			ID3D11Resource* nativeDepth;
			UINT omUavSlots;

			Ref<ID3D11ComputeShader> previousShader;
			Ref<ID3D11ShaderResourceView> previousInput;
			Ref<ID3D11Buffer> previousConstants;
			Slots<ID3D11UnorderedAccessView, 2> previousOutputs;
			UINT first{}, count{}, dispatches{};
			bool changed{}, detached{}, copied{};

			bool Current() const noexcept { return request.authority.current(request.authority.state, request.stamp); }

			bool Target(bool a_detached, bool a_requireNoColor) noexcept
			{
				Slots<ID3D11RenderTargetView, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> targets;
				Ref<ID3D11DepthStencilView> depth;
				context.OMGetRenderTargets(a_requireNoColor ? static_cast<UINT>(targets.values.size()) : 0,
					a_requireNoColor ? targets.values.data() : nullptr, depth.GetAddressOf());
				return depth.Get() == (a_detached ? nullptr : request.target) && targets.Empty();
			}

			bool Begin() noexcept
			{
				const bool needsCopy = !request.earlierCopy;
				if (!Target(false, needsCopy))
					return false;
				if (needsCopy) {
					Slots<ID3D11UnorderedAccessView, D3D11_1_UAV_SLOT_COUNT> outputs;
					context.OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, omUavSlots, outputs.values.data());
					if (!outputs.Empty())
						return false;
				}
				std::array<D3D11_VIEWPORT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> viewports{};
				UINT viewCount = static_cast<UINT>(viewports.size());
				context.RSGetViewports(&viewCount, viewports.data());
				const auto& viewport = viewports.front();
				const Viewport actual{ viewport.TopLeftX, viewport.TopLeftY, viewport.Width, viewport.Height,
					viewport.MinDepth, viewport.MaxDepth };
				if (viewCount != 1 || actual != request.stamp.viewport)
					return false;
				Ref<ID3D11Predicate> predicate;
				BOOL predicateValue{};
				context.GetPredication(predicate.GetAddressOf(), &predicateValue);
				if (predicate)
					return false;
				Ref<ID3D11ClassInstance> linked;
				UINT linkage = 1;
				context.CSGetShader(previousShader.GetAddressOf(), linked.GetAddressOf(), &linkage);
				if (linked || linkage)
					return false;
				context.CSGetShaderResources(0, 1, previousInput.GetAddressOf());
				context.CSGetConstantBuffers1(0, 1, previousConstants.GetAddressOf(), &first, &count);
				context.CSGetUnorderedAccessViews(0, 2, previousOutputs.values.data());
				Ref<ID3D11ShaderResourceView> selectorInput;
				context.CSGetShaderResources(3, 1, selectorInput.GetAddressOf());
				// These private resources are never bound outside this producer and page
				// t3, which must already have been restored before the next build.
				return !Alias(previousInput.Get(), pyramid) && !Alias(previousInput.Get(), copy) &&
				       !Alias(selectorInput.Get(), pyramid) && !Alias(selectorInput.Get(), copy) &&
				       !Alias(previousOutputs.values[0], pyramid) && !Alias(previousOutputs.values[1], pyramid);
			}

			bool Copy() noexcept
			{
				context.OMSetRenderTargets(0, nullptr, nullptr);
				detached = true;
				if (!Target(true, true))
					return false;
				context.CopyResource(copy, nativeDepth);
				copied = true;
				return RestoreTarget();
			}

			bool RestoreTarget() noexcept
			{
				context.OMSetRenderTargets(0, nullptr, request.target);
				detached = !Target(false, true);
				return !detached;
			}

			bool Constants() noexcept
			{
				changed = true;
				context.UpdateSubresource(cb, 0, nullptr, &constants, 0, 0);
				context.CSSetConstantBuffers(0, 1, &cb);
				Ref<ID3D11Buffer> bound;
				UINT begin{}, length{};
				context.CSGetConstantBuffers1(0, 1, bound.GetAddressOf(), &begin, &length);
				return bound.Get() == cb && !begin && length >= sizeof(BuildConstants) / 16;
			}

			void Unbind() noexcept
			{
				std::array<ID3D11UnorderedAccessView*, 2> nullOutputs{};
				ID3D11ShaderResourceView* nullInput{};
				context.CSSetUnorderedAccessViews(0, 2, nullOutputs.data(), preserveCounts.data());
				context.CSSetShaderResources(0, 1, &nullInput);
			}

			bool Bind(const PyramidStep& a_step) noexcept
			{
				Unbind();
				const bool base = a_step.kind == PyramidStepKind::Base;
				const bool pair = a_step.kind == PyramidStepKind::ReducePair;
				auto* shader = base ? kernels.base : pair ? kernels.reducePair : kernels.reduce;
				auto* input = base ? source : read[a_step.inputMip].Get();
				std::array outputs{ write[a_step.outputMip].Get(), pair ? write[a_step.outputMip + 1].Get() : nullptr };
				context.CSSetShader(shader, nullptr, 0);
				context.CSSetShaderResources(0, 1, &input);
				context.CSSetUnorderedAccessViews(0, 2, outputs.data(), preserveCounts.data());
				Ref<ID3D11ComputeShader> actualShader;
				Ref<ID3D11ShaderResourceView> actualInput;
				Slots<ID3D11UnorderedAccessView, 2> actualOutputs;
				context.CSGetShader(actualShader.GetAddressOf(), nullptr, nullptr);
				context.CSGetShaderResources(0, 1, actualInput.GetAddressOf());
				context.CSGetUnorderedAccessViews(0, 2, actualOutputs.values.data());
				return actualShader.Get() == shader && actualInput.Get() == input && actualOutputs.values == outputs;
			}

			void Dispatch(const PyramidStep& a_step) noexcept
			{
				context.Dispatch(a_step.groups.width, a_step.groups.height, 1);
				++dispatches;
			}

			bool Restore() noexcept
			{
				if (detached && !RestoreTarget())
					return false;
				if (!changed)
					return true;
				Unbind();
				context.CSSetShader(previousShader.Get(), nullptr, 0);
				auto* buffer = previousConstants.Get();
				if (buffer && (first || count != D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT))
					context.CSSetConstantBuffers1(0, 1, &buffer, &first, &count);
				else
					context.CSSetConstantBuffers(0, 1, &buffer);
				auto* input = previousInput.Get();
				context.CSSetShaderResources(0, 1, &input);
				context.CSSetUnorderedAccessViews(0, 2, previousOutputs.values.data(), preserveCounts.data());
				Ref<ID3D11ComputeShader> shader;
				Ref<ID3D11ShaderResourceView> srv;
				Ref<ID3D11Buffer> bound;
				Slots<ID3D11UnorderedAccessView, 2> outputs;
				UINT begin{}, length{};
				context.CSGetShader(shader.GetAddressOf(), nullptr, nullptr);
				context.CSGetShaderResources(0, 1, srv.GetAddressOf());
				context.CSGetConstantBuffers1(0, 1, bound.GetAddressOf(), &begin, &length);
				context.CSGetUnorderedAccessViews(0, 2, outputs.values.data());
				return shader.Get() == previousShader.Get() && srv.Get() == input && bound.Get() == buffer &&
				       (!buffer || (begin == first && length == count)) && outputs.values == previousOutputs.values;
			}
		};
	}

	bool DepthPyramid::Owner() const noexcept { return owner_ && owner_ == GetCurrentThreadId(); }

	bool DepthPyramid::Initialize(ID3D11DeviceContext1* a_context, const PyramidKernels& a_kernels) noexcept
	{
		if (owner_ || !a_context || a_context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
			return false;
		Ref<ID3D11Device> device;
		a_context->GetDevice(device.GetAddressOf());
		if (!device || device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0 || !SameDevice(a_kernels.base, device.Get()) ||
			!SameDevice(a_kernels.reduce, device.Get()) || (a_kernels.reducePair && !SameDevice(a_kernels.reducePair, device.Get())))
			return false;
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = sizeof(BuildConstants);
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		Ref<ID3D11Buffer> constants;
		if (device->CreateBuffer(&desc, nullptr, constants.GetAddressOf()) != S_OK || !constants)
			return false;
		Util::SetResourceName(constants.Get(), "UtilityVisibility::Pyramid Params");
		constants_ = std::move(constants);
		context_ = a_context;
		device_ = std::move(device);
		base_ = a_kernels.base;
		reduce_ = a_kernels.reduce;
		reducePair_ = a_kernels.reducePair;
		owner_ = GetCurrentThreadId();
		return true;
	}

	bool DepthPyramid::Prepare(Extent a_depthExtent, DepthFamily a_family, bool a_privateCopy, std::uint64_t a_byteCap) noexcept
	{
		if (!Owner() || busy_ || failedRestore_)
			return false;
		const auto shape = RequiredPyramid(a_depthExtent);
		const auto family = Describe(a_family);
		if (!shape.mipCount || !family.bytes)
			return false;
		std::uint64_t bytes = a_privateCopy ? std::uint64_t{ a_depthExtent.width } * a_depthExtent.height * family.bytes : 0;
		for (Word i = 0; i < shape.mipCount; ++i) {
			const auto extent = MipExtent(shape, i);
			bytes += std::uint64_t{ extent.width } * extent.height * 4;
		}
		if (bytes > a_byteCap)
			return false;
		if (resources_.read && resources_.shape == shape && resources_.extent == a_depthExtent &&
			resources_.family == a_family && static_cast<bool>(resources_.copy) == a_privateCopy)
			return true;

		Resources next;
		next.extent = a_depthExtent;
		next.shape = shape;
		next.family = a_family;
		D3D11_TEXTURE2D_DESC desc{};
		desc.ArraySize = 1;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		if (a_privateCopy) {
			desc.Width = a_depthExtent.width;
			desc.Height = a_depthExtent.height;
			desc.MipLevels = 1;
			desc.Format = family.texture;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			if (device_->CreateTexture2D(&desc, nullptr, next.copy.GetAddressOf()) != S_OK ||
			    !MatchesPrivateTexture(device_.Get(), next.copy.Get(), desc) ||
				!CreateRead(device_.Get(), next.copy.Get(), family.sampled, 0, 1, next.copyRead.GetAddressOf()))
				return false;
			Util::SetResourceName(next.copy.Get(), "UtilityVisibility::Physical Depth Copy");
			Util::SetResourceName(next.copyRead.Get(), "UtilityVisibility::Physical Depth SRV");
		}
		desc.Width = shape.base.width;
		desc.Height = shape.base.height;
		desc.MipLevels = shape.mipCount;
		desc.Format = DXGI_FORMAT_R32_FLOAT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		if (device_->CreateTexture2D(&desc, nullptr, next.texture.GetAddressOf()) != S_OK ||
		    !MatchesPrivateTexture(device_.Get(), next.texture.Get(), desc) ||
		    (next.copy && next.texture.Get() == next.copy.Get()) ||
			!CreateRead(device_.Get(), next.texture.Get(), desc.Format, 0, shape.mipCount, next.read.GetAddressOf()))
			return false;
		Util::SetResourceName(next.texture.Get(), "UtilityVisibility::Farthest Pyramid");
		Util::SetResourceName(next.read.Get(), "UtilityVisibility::Whole Pyramid SRV");
		for (Word i = 0; i < shape.mipCount; ++i) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC view{};
			view.Format = desc.Format;
			view.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
			view.Texture2D.MipSlice = i;
			if (!CreateRead(device_.Get(), next.texture.Get(), desc.Format, i, 1, next.mipRead[i].GetAddressOf()) ||
				device_->CreateUnorderedAccessView(next.texture.Get(), &view, next.mipWrite[i].GetAddressOf()) != S_OK ||
				!UsesPrivateTexture(device_.Get(), next.mipWrite[i].Get(), next.texture.Get()))
				return false;
			D3D11_UNORDERED_ACCESS_VIEW_DESC actual{};
			next.mipWrite[i]->GetDesc(&actual);
			if (actual.ViewDimension != view.ViewDimension || actual.Format != view.Format || actual.Texture2D.MipSlice != i)
				return false;
			Util::SetResourceName(next.mipRead[i].Get(), "UtilityVisibility::Pyramid Mip %u SRV", i);
			Util::SetResourceName(next.mipWrite[i].Get(), "UtilityVisibility::Pyramid Mip %u UAV", i);
		}
		Invalidate();
		resources_ = std::move(next);
		return true;
	}

	BuildResult DepthPyramid::Build(const BuildRequest& a_request, Word a_frameBudget) noexcept
	{
		if (!Owner() || busy_)
			return { {}, BuildStatus::WrongOwner };
		if (!resources_.read || failedRestore_)
			return { {}, failedRestore_ ? BuildStatus::RestoreFailed : BuildStatus::NotReady };
		struct Scope {
			bool& value;
			explicit Scope(bool& a_value) noexcept : value(a_value) { value = true; }
			~Scope() { value = false; }
		} busy(busy_);
		const auto& stamp = a_request.stamp;
		BuildConstants params;
		if (!a_request.target || stamp.depthTarget != a_request.target || stamp.device != device_.Get() ||
			stamp.context != context_.Get() || !a_request.physicalSamples || !a_request.authority.current ||
			a_request.lastOccluderOrdinal >= a_request.firstConsumerOrdinal ||
			!PreparePyramidPass(stamp, a_request.direction, 0, params) ||
			!a_request.authority.current(a_request.authority.state, stamp))
			return { {}, BuildStatus::Authority };
		if (published_.published && published_.stamp == stamp && published_.direction == a_request.direction &&
			published_.lastOccluderOrdinal <= a_request.lastOccluderOrdinal)
			return { published_, BuildStatus::Reused };
		if (resources_.extent != stamp.target || !SameDevice(a_request.target, device_.Get()))
			return { {}, BuildStatus::Resource };

		const auto family = Describe(resources_.family);
		D3D11_DEPTH_STENCIL_VIEW_DESC targetDesc{};
		a_request.target->GetDesc(&targetDesc);
		Ref<ID3D11Resource> nativeDepth;
		a_request.target->GetResource(nativeDepth.GetAddressOf());
		if (targetDesc.Format != family.target || targetDesc.ViewDimension != D3D11_DSV_DIMENSION_TEXTURE2D ||
			targetDesc.Flags || targetDesc.Texture2D.MipSlice || !MatchTexture(nativeDepth.Get(), stamp.target, family, true))
			return { {}, BuildStatus::Resource };
		auto* source = a_request.earlierCopy;
		if (source) {
			D3D11_SHADER_RESOURCE_VIEW_DESC view{};
			source->GetDesc(&view);
			Ref<ID3D11Resource> input;
			source->GetResource(input.GetAddressOf());
			if (!SameDevice(source, device_.Get()) || view.Format != family.sampled ||
				view.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D || view.Texture2D.MostDetailedMip || view.Texture2D.MipLevels != 1 ||
				input.Get() == nativeDepth.Get() || !MatchTexture(input.Get(), stamp.target, family, false))
				return { {}, BuildStatus::MissingSource };
		} else {
			source = resources_.copyRead.Get();
			if (!source || !resources_.copy || nativeDepth.Get() == resources_.copy.Get() ||
			    nativeDepth.Get() == resources_.texture.Get())
				return { {}, BuildStatus::MissingSource };
		}

		if (stamp.frame < budgetFrame_ || !a_frameBudget || serial_ == (std::numeric_limits<std::uint64_t>::max)())
			return { {}, BuildStatus::Budget };
		if (stamp.frame > budgetFrame_) {
			budgetFrame_ = stamp.frame;
			attempts_ = 0;
		}
		if (attempts_ >= a_frameBudget)
			return { {}, BuildStatus::Budget };
		++attempts_;
		published_ = {};
		source_.Reset();
		target_.Reset();

		const auto schedule = SchedulePyramid(resources_.shape, reducePair_.Get() != nullptr);
		const PyramidKernels kernels{ base_.Get(), reduce_.Get(), reducePair_.Get() };
		const UINT omSlots = device_->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_1 ? D3D11_1_UAV_SLOT_COUNT : D3D11_PS_CS_UAV_REGISTER_COUNT;
		Adapter adapter{ *context_.Get(), a_request, params, kernels, resources_.mipRead, resources_.mipWrite,
			source, constants_.Get(), resources_.copy.Get(), resources_.texture.Get(), nativeDepth.Get(), omSlots };
		const auto result = EncodePyramid(adapter, schedule, !a_request.earlierCopy);
		if (result == EncodeResult::Encoded) {
			source_ = source;
			target_ = a_request.target;
			published_ = { stamp, ++serial_, a_request.lastOccluderOrdinal, source, resources_.read.Get(), resources_.shape,
				a_request.direction, family.format, true, true };
			return { published_, BuildStatus::Built, adapter.dispatches, adapter.copied };
		}
		failedRestore_ = result == EncodeResult::RestoreFailed;
		const auto status = failedRestore_ ? BuildStatus::RestoreFailed : result == EncodeResult::Stale ? BuildStatus::Stale :
		                                            result == EncodeResult::Binding ? BuildStatus::Binding : BuildStatus::State;
		return { {}, status, adapter.dispatches, adapter.copied };
	}

	ID3D11ShaderResourceView* DepthPyramid::Borrow(const PyramidReceipt& a_receipt) const noexcept
	{
		return Owner() && !busy_ && !failedRestore_ && published_.published && a_receipt == published_ ? resources_.read.Get() : nullptr;
	}

	void DepthPyramid::Invalidate() noexcept
	{
		if (Owner() && !busy_) {
			published_ = {};
			source_.Reset();
			target_.Reset();
		}
	}

	void DepthPyramid::Close() noexcept
	{
		if (!Owner() || busy_)
			return;
		Invalidate();
		resources_ = {};
		constants_.Reset();
		reducePair_.Reset();
		reduce_.Reset();
		base_.Reset();
		context_.Reset();
		device_.Reset();
		owner_ = 0;
		budgetFrame_ = 0;
		attempts_ = 0;
		failedRestore_ = false;
	}
}
