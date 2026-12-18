#include "LabCulling.h"
#include "LabSpatial.h"

#include <d3d11_1.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <tuple>
#include <utility>

#pragma comment(lib, "d3dcompiler.lib")

#ifndef LAB_CULLING_STANDALONE
namespace Util
{
	void SetResourceName(ID3D11DeviceChild*, const char*, ...);
}
#endif

namespace LabCulling
{
	using Microsoft::WRL::ComPtr;

	namespace
	{
		constexpr UINT Threads = 64;
		constexpr UINT MaxRecords = Threads * D3D11_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION;
		constexpr UINT ArgsSize = sizeof(D3D11_DRAW_INDEXED_INSTANCED_INDIRECT_ARGS);
		static_assert(ArgsSize == 20);
		static_assert(sizeof(Group) == 32 && sizeof(Instance) == 48 && sizeof(Draw) == 20);

		struct FrameConstants
		{
			float matrix[16];
			UINT width, height;
			float minimumPixels, depthBias;
			UINT groupCount, instanceCount, drawCount, reverseZ;
			UINT mipCount, pad[3]{};
			float origin[4]{};
			float viewport[4];
			UINT depthX, depthY;
			float minDepth, maxDepth;
		};
		static_assert(sizeof(FrameConstants) == 160);

		void Name(ID3D11DeviceChild* object, const char* name)
		{
#ifndef LAB_CULLING_STANDALONE
			Util::SetResourceName(object, "LabCulling::%s", name);
#else
			(void)object;
			(void)name;
#endif
		}

		HRESULT Buffer(ID3D11Device* device, const char* name, UINT count, UINT stride, UINT bind,
			UINT misc, const void* data, ID3D11Buffer** out)
		{
			const D3D11_BUFFER_DESC desc{ count * stride, D3D11_USAGE_DEFAULT, bind, 0, misc,
				misc == D3D11_RESOURCE_MISC_BUFFER_STRUCTURED ? stride : 0 };
			const D3D11_SUBRESOURCE_DATA source{ data, 0, 0 };
			const HRESULT result = device->CreateBuffer(&desc, data ? &source : nullptr, out);
			if (SUCCEEDED(result))
				Name(*out, name);
			return result;
		}

		HRESULT Structured(ID3D11Device* device, const char* name, UINT count, UINT stride, const void* data,
			ID3D11ShaderResourceView** srv, ID3D11UnorderedAccessView** uav = nullptr)
		{
			ComPtr<ID3D11Buffer> buffer;
			const UINT bind = D3D11_BIND_SHADER_RESOURCE | (uav ? D3D11_BIND_UNORDERED_ACCESS : 0);
			HRESULT result = Buffer(device, name, count, stride, bind,
				D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, data, &buffer);
			if (FAILED(result))
				return result;
			result = device->CreateShaderResourceView(buffer.Get(), nullptr, srv);
			if (FAILED(result))
				return result;
			Name(*srv, name);
			if (!uav)
				return result;
			result = device->CreateUnorderedAccessView(buffer.Get(), nullptr, uav);
			if (SUCCEEDED(result))
				Name(*uav, name);
			return result;
		}

		bool Contains(const Bounds& group, const Bounds& child)
		{
			for (UINT axis = 0; axis < 3; ++axis) {
				if (!std::isfinite(group.min[axis]) || !std::isfinite(group.max[axis]) ||
					!std::isfinite(child.min[axis]) || !std::isfinite(child.max[axis]) ||
					child.min[axis] > child.max[axis] ||
					group.min[axis] > child.min[axis] || group.max[axis] < child.max[axis])
					return false;
			}
			return true;
		}

		Viewport RasterViewport(const Frame& frame)
		{
			if (frame.viewport.width > 0 && frame.viewport.height > 0)
				return frame.viewport;

			Viewport viewport;
			viewport.width = static_cast<float>(frame.width);
			viewport.height = static_cast<float>(frame.height);
			return viewport;
		}

		bool CompatibleDepth(ID3D11ShaderResourceView* srv, const Frame& frame, DepthDiagnostics& diagnostics)
		{
			diagnostics = {};
			diagnostics.status = "no trusted depth SRV";
			if (!srv)
				return false;

			D3D11_SHADER_RESOURCE_VIEW_DESC view{};
			srv->GetDesc(&view);
			diagnostics.format = view.Format;
			ComPtr<ID3D11Resource> resource;
			srv->GetResource(&resource);
			ComPtr<ID3D11Texture2D> texture;
			if (FAILED(resource.As(&texture))) {
				diagnostics.status = "depth resource is not Texture2D";
				return false;
			}

			D3D11_TEXTURE2D_DESC desc{};
			texture->GetDesc(&desc);
			diagnostics.width = desc.Width;
			diagnostics.height = desc.Height;
			diagnostics.samples = desc.SampleDesc.Count;
			if (desc.SampleDesc.Count != 1) {
				diagnostics.status = "multisampled depth";
				return false;
			}
			if (view.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D || desc.ArraySize != 1) {
				diagnostics.status = "depth SRV is not a single Texture2D view";
				return false;
			}
			diagnostics.mip = view.Texture2D.MostDetailedMip;
			if (diagnostics.mip != 0) {
				diagnostics.status = "depth SRV excludes mip zero";
				return false;
			}
			if (view.Format != DXGI_FORMAT_R32_FLOAT && view.Format != DXGI_FORMAT_R16_UNORM &&
				view.Format != DXGI_FORMAT_R24_UNORM_X8_TYPELESS && view.Format != DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS) {
				diagnostics.status = "unsupported depth SRV format";
				return false;
			}

			const auto viewport = RasterViewport(frame);
			if (frame.viewport.width == 0 && (desc.Width != frame.width || desc.Height != frame.height)) {
				diagnostics.status = "depth extent differs from implicit full viewport";
				return false;
			}
			if (viewport.x > desc.Width || frame.width > desc.Width - viewport.x ||
				viewport.y > desc.Height || frame.height > desc.Height - viewport.y) {
				diagnostics.status = "viewport envelope extends outside depth texture";
				return false;
			}
			return true;
		}

		struct CpuRect
		{
			bool visible = true, clipped = false;
			float left = 1, right = -1, top = 1, bottom = -1, nearest = 0;
		};
		// Reference evaluates all clip planes and the projected nearest bound independently
		// of mip selection. The depth reference tests base-level pixels directly.
		CpuRect Project(const Bounds& bounds, const Frame& frame)
		{
			std::array<int, 6> outside{};
			CpuRect result;
			result.nearest = frame.reverseZ ? 0.0f : 1.0f;
			for (int i = 0; i < 8; ++i) {
				const float vertex[4] = {
					(i & 1 ? bounds.max[0] : bounds.min[0]) - frame.worldOrigin[0],
					(i & 2 ? bounds.max[1] : bounds.min[1]) - frame.worldOrigin[1],
					(i & 4 ? bounds.max[2] : bounds.min[2]) - frame.worldOrigin[2], 1
				};
				float clip[4]{};
				for (int col = 0; col < 4; ++col)
					for (int row = 0; row < 4; ++row)
						clip[col] += vertex[row] * frame.worldToClip[row * 4 + col];
				if (!std::all_of(std::begin(clip), std::end(clip), [](float x) { return std::isfinite(x); })) {
					result.clipped = true;
					return result;
				}
				const auto [x, y, z, w] = std::tuple{ clip[0], clip[1], clip[2], clip[3] };
				const float epsilon = 1e-5f * (std::max)(std::abs(w), 1.0f);
				const float planes[] = { x+w, w-x, y+w, w-y, z, w-z };
				for (int plane = 0; plane < 6; ++plane)
					outside[plane] += planes[plane] < -epsilon;
				if (w <= epsilon || z <= epsilon || w-z <= epsilon) {
					result.clipped = true;
					continue;
				}
				result.left = (std::min)(result.left, x/w);
				result.right = (std::max)(result.right, x/w);
				result.top = (std::min)(result.top, -y/w);
				result.bottom = (std::max)(result.bottom, -y/w);
				const float depth = z/w;
				result.nearest = frame.reverseZ ? (std::max)(result.nearest, depth) : (std::min)(result.nearest, depth);
			}
			result.visible = std::none_of(outside.begin(), outside.end(), [](int count) { return count == 8; });
			result.clipped |= result.left <= -1 || result.right >= 1 || result.top <= -1 || result.bottom >= 1;
			return result;
		}

		// Holding references keeps the captured objects alive across rebinding.
		struct ComputeState
		{
			explicit ComputeState(ID3D11DeviceContext* ctx) : context(ctx)
			{
				context->CSGetShader(&shader, classes.data(), &classCount);
				if (SUCCEEDED(context->QueryInterface(IID_PPV_ARGS(&context1))))
					context1->CSGetConstantBuffers1(0, static_cast<UINT>(cbs.size()), cbs.data(), firstConstants.data(), numConstants.data());
				else
					context->CSGetConstantBuffers(0, static_cast<UINT>(cbs.size()), cbs.data());
				context->CSGetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.data());
				context->CSGetUnorderedAccessViews(0, static_cast<UINT>(uavs.size()), uavs.data());
			}

			~ComputeState()
			{
				context->CSSetShader(shader.Get(), classes.data(), classCount);
				if (context1)
					context1->CSSetConstantBuffers1(0, static_cast<UINT>(cbs.size()), cbs.data(), firstConstants.data(), numConstants.data());
				else
					context->CSSetConstantBuffers(0, static_cast<UINT>(cbs.size()), cbs.data());
				context->CSSetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.data());
				context->CSSetUnorderedAccessViews(0, static_cast<UINT>(uavs.size()), uavs.data(), nullptr);
				for (auto* object : cbs) if (object) object->Release();
				for (auto* object : srvs) if (object) object->Release();
				for (auto* object : uavs) if (object) object->Release();
				for (UINT i = 0; i < classCount; ++i) if (classes[i]) classes[i]->Release();
			}

			ID3D11DeviceContext* context;
			ComPtr<ID3D11DeviceContext1> context1;
			std::array<UINT, 2> firstConstants{}, numConstants{};
			ComPtr<ID3D11ComputeShader> shader;
			std::array<ID3D11ClassInstance*, D3D11_SHADER_MAX_INTERFACES> classes{};
			UINT classCount = static_cast<UINT>(classes.size());
			std::array<ID3D11Buffer*, 2> cbs{};
			std::array<ID3D11ShaderResourceView*, 6> srvs{};
			std::array<ID3D11UnorderedAccessView*, 4> uavs{};
		};
	}

	bool SetViewport(Frame& frame, const D3D11_VIEWPORT& view)
	{
		const float right = view.TopLeftX + view.Width;
		const float bottom = view.TopLeftY + view.Height;
		constexpr float limit = D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION;
		if (!std::isfinite(view.TopLeftX) || !std::isfinite(view.TopLeftY) ||
			!std::isfinite(right) || !std::isfinite(bottom) ||
			!std::isfinite(view.MinDepth) || !std::isfinite(view.MaxDepth) ||
			view.TopLeftX < 0 || view.TopLeftY < 0 || view.Width <= 0 || view.Height <= 0 ||
			right > limit || bottom > limit ||
			right <= view.TopLeftX || bottom <= view.TopLeftY ||
			view.MinDepth < 0 || view.MaxDepth > 1 || view.MinDepth >= view.MaxDepth)
			return false;

		const float ix = std::floor(view.TopLeftX), iy = std::floor(view.TopLeftY);
		frame.width = static_cast<UINT>(std::ceil(right) - ix);
		frame.height = static_cast<UINT>(std::ceil(bottom) - iy);
		frame.viewport = { static_cast<UINT>(ix), static_cast<UINT>(iy),
			view.TopLeftX - ix, view.TopLeftY - iy, view.Width, view.Height, view.MinDepth, view.MaxDepth };
		return true;
	}

	bool SetDepthOrder(Frame& frame, std::span<const float, 16> projection, float nearPlane, float farPlane)
	{
		if (!std::isfinite(nearPlane) || !std::isfinite(farPlane) || nearPlane <= 0 || farPlane <= nearPlane)
			return false;

		// In a perspective matrix the sign of the z coefficient of clip w
		// identifies which direction in camera space is in front of the eye.
		const float direction = std::signbit(projection[11]) ? -1.0f : 1.0f;
		const auto project = [&](float distance) {
			const float z = distance * direction;
			const float w = z * projection[11] + projection[15];
			return w > 0.0f ? (z * projection[10] + projection[14]) / w : std::numeric_limits<float>::quiet_NaN();
		};
		const float front = project(nearPlane), back = project(farPlane);
		constexpr float tolerance = 0.02f;
		if (!std::isfinite(front) || !std::isfinite(back) ||
			std::abs((std::min)(front, back)) > tolerance ||
			std::abs((std::max)(front, back) - 1.0f) > tolerance)
			return false;
		frame.reverseZ = front > back;
		return true;
	}

	bool ReferenceVisible(const Bounds& bounds, const Frame& frame, std::span<const float> depth)
	{
		auto projection = Project(bounds, frame);
		if (!projection.visible || projection.clipped)
			return projection.visible;
		const auto viewport = RasterViewport(frame);
		const auto screen = [](float x, float size) { return (x + 1) * size / 2; };
		const float x0 = screen(projection.left, viewport.width) + viewport.subpixelX, x1 = screen(projection.right, viewport.width) + viewport.subpixelX;
		const float y0 = screen(projection.top, viewport.height) + viewport.subpixelY, y1 = screen(projection.bottom, viewport.height) + viewport.subpixelY;
		if ((std::max)(x1-x0, y1-y0) + 1e-3f < frame.minimumPixels)
			return false;
		if (frame.width == 0 || frame.height == 0 || depth.size() != static_cast<size_t>(frame.width) * frame.height)
			return true;
		const int firstX = (std::max)(0, static_cast<int>(std::floor(x0)) - 1);
		const int lastX = (std::min)(static_cast<int>(frame.width) - 1, static_cast<int>(std::ceil(x1)) + 1);
		const int firstY = (std::max)(0, static_cast<int>(std::floor(y0)) - 1);
		const int lastY = (std::min)(static_cast<int>(frame.height) - 1, static_cast<int>(std::ceil(y1)) + 1);
		const float bias = (std::max)(frame.depthBias, 1e-5f);
		const float nearest = viewport.minDepth + projection.nearest * (viewport.maxDepth - viewport.minDepth);
		for (int y = firstY; y <= lastY; ++y)
			for (int x = firstX; x <= lastX; ++x) {
				const float centerX = static_cast<float>(x) + 0.5f, centerY = static_cast<float>(y) + 0.5f;
				if (centerX < viewport.subpixelX || centerY < viewport.subpixelY ||
					centerX >= viewport.subpixelX + viewport.width || centerY >= viewport.subpixelY + viewport.height)
					return true;
				const float sample = depth[static_cast<size_t>(y) * frame.width + x];
				if (!std::isfinite(sample) || sample < viewport.minDepth || sample > viewport.maxDepth)
					return true;
				if (frame.reverseZ ? nearest >= sample - bias : nearest <= sample + bias)
					return true;
			}
		return false;
	}

	HRESULT Culling::Initialize(ID3D11Device* device, const wchar_t* shaderPath, Layout layout, const wchar_t* spatialShaderPath)
	{
		if (!device || !shaderPath)
			return E_INVALIDARG;
		if (device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0)
			return E_NOTIMPL;

		if (layout > Layout::Spatial || (layout == Layout::Spatial && !spatialShaderPath))
			return E_INVALIDARG;
		Culling replacement;
		replacement.layout_ = layout;
		replacement.device_ = device;
		const auto compile = [&](const char* entry, ID3D11ComputeShader** out, const wchar_t* source = nullptr) {
			ComPtr<ID3DBlob> code, messages;
			HRESULT result = D3DCompileFromFile(source ? source : shaderPath, nullptr, nullptr, entry, "cs_5_0",
				D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS,
				0, &code, &messages);
			if (messages)
				OutputDebugStringA(static_cast<const char*>(messages->GetBufferPointer()));
			if (FAILED(result))
				return result;
			result = device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, out);
			if (SUCCEEDED(result))
				Name(*out, entry);
			return result;
		};

		HRESULT result = compile("CopyDepth", &replacement.depthCopy_);
		if (FAILED(result)) return result;
		result = compile("ReduceDepth", &replacement.reduce_);
		if (FAILED(result)) return result;
		result = compile("ResetDraws", &replacement.reset_);
		if (FAILED(result)) return result;
		result = layout == Layout::Spatial ? compile("CullRegions", &replacement.groups_, spatialShaderPath) :
			compile("CullGroups", &replacement.groups_);
		if (FAILED(result)) return result;
		result = compile("CullInstances", &replacement.instances_);
		if (FAILED(result)) return result;
		result = Buffer(device, "Frame", 1, sizeof(FrameConstants), D3D11_BIND_CONSTANT_BUFFER, 0, nullptr, &replacement.frameCB_);
		if (FAILED(result)) return result;
		result = Buffer(device, "Reduction", 1, 16, D3D11_BIND_CONSTANT_BUFFER, 0, nullptr, &replacement.reduceCB_);
		if (FAILED(result)) return result;

		*this = std::move(replacement);
		return S_OK;
	}

	HRESULT Culling::Upload(std::span<const Group> groups, std::span<const Instance> instances, std::span<const Draw> draws)
	{
		epoch_ = pass_ = 0;
		if (!device_)
			return E_UNEXPECTED;
		if (groups.empty() || instances.empty() || draws.empty() ||
		    groups.size() > MaxRecords || instances.size() > MaxRecords || draws.size() > MaxRecords)
			return E_INVALIDARG;

		std::vector<UINT> counts(draws.size());
		for (const auto& instance : instances) {
			if (instance.group >= groups.size() || instance.draw >= draws.size() ||
				!Contains(groups[instance.group].bounds, instance.bounds))
				return E_INVALIDARG;
			++counts[instance.draw];
		}

		std::vector<std::pair<UINT, UINT>> segments;
		segments.reserve(draws.size());
		UINT visibleCount = 0;
		for (size_t i = 0; i < draws.size(); ++i) {
			const auto& draw = draws[i];
			if (draw.visibleCapacity < counts[i] || draw.visibleBase > MaxRecords ||
				draw.visibleCapacity > MaxRecords - draw.visibleBase)
				return E_INVALIDARG;
			if (!draw.visibleCapacity)
				continue;
			const UINT end = draw.visibleBase + draw.visibleCapacity;
			segments.emplace_back(draw.visibleBase, end);
			visibleCount = (std::max)(visibleCount, end);
		}
		std::sort(segments.begin(), segments.end());
		for (size_t i = 1; i < segments.size(); ++i)
			if (segments[i - 1].second > segments[i].first)
				return E_INVALIDARG;

		ComPtr<ID3D11ShaderResourceView> group, instance, draw, groupResult, visible;
		ComPtr<ID3D11UnorderedAccessView> groupUav, visibleUav, argsUav;
		ComPtr<ID3D11Buffer> args;
		const auto gc = static_cast<UINT>(groups.size());
		const auto ic = static_cast<UINT>(instances.size());
		const auto dc = static_cast<UINT>(draws.size());
		const bool spatial = layout_ == Layout::Spatial;
		LabSpatial::Tree tree;
		std::vector<Instance> remapped;
		if (spatial) {
			std::vector<LabSpatial::Box> boxes(instances.size());
			for (size_t i = 0; i < instances.size(); ++i) {
				std::copy_n(instances[i].bounds.min, 3, boxes[i].lower.begin());
				std::copy_n(instances[i].bounds.max, 3, boxes[i].upper.begin());
			}
			tree = LabSpatial::Build(boxes);
			if (!tree.roots || tree.slots.size() != instances.size() || tree.nodes.size() > MaxRecords)
				return E_INVALIDARG;
			remapped.assign(instances.begin(), instances.end());
			for (size_t i = 0; i < instances.size(); ++i)
				remapped[i].group = tree.slots[i];
			instances = remapped;
		}
		HRESULT result = spatial ?
			Structured(device_.Get(), "Spatial nodes", static_cast<UINT>(tree.nodes.size()), sizeof(LabSpatial::Node), tree.nodes.data(), &group) :
			Structured(device_.Get(), "Groups", gc, sizeof(Group), groups.data(), &group);
		if (FAILED(result)) return result;
		result = Structured(device_.Get(), "Instances", ic, sizeof(Instance), instances.data(), &instance);
		if (FAILED(result)) return result;
		result = Structured(device_.Get(), "Draws", dc, sizeof(Draw), draws.data(), &draw);
		if (FAILED(result)) return result;
		result = Structured(device_.Get(), "Group visibility", spatial ? ic : gc, sizeof(UINT), nullptr, &groupResult, &groupUav);
		if (FAILED(result)) return result;
		result = Structured(device_.Get(), "Visible indices", visibleCount, sizeof(UINT), nullptr, &visible, &visibleUav);
		if (FAILED(result)) return result;
		bool single = draws.size() == instances.size();
		for (size_t i = 0; single && i < instances.size(); ++i)
			single = instances[i].draw == i && draws[i].visibleCapacity == 1;
		const UINT bindings = single ? D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE : D3D11_BIND_UNORDERED_ACCESS;
		result = Buffer(device_.Get(), "Indirect arguments", dc, ArgsSize, bindings,
			D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS | D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS, nullptr, &args);
		if (FAILED(result)) return result;

		ComPtr<ID3D11ShaderResourceView> memberSRV;
		if (single) {
			D3D11_SHADER_RESOURCE_VIEW_DESC raw{};
			raw.Format = DXGI_FORMAT_R32_TYPELESS;
			raw.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
			raw.BufferEx.NumElements = dc * (ArgsSize / 4);
			raw.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
			result = device_->CreateShaderResourceView(args.Get(), &raw, &memberSRV);
			if (FAILED(result)) return result;
			Name(memberSRV.Get(), "Member visibility arguments");
		}

		D3D11_UNORDERED_ACCESS_VIEW_DESC view{};
		view.Format = DXGI_FORMAT_R32_TYPELESS;
		view.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		view.Buffer.NumElements = dc * ArgsSize / sizeof(UINT);
		view.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
		result = device_->CreateUnorderedAccessView(args.Get(), &view, &argsUav);
		if (FAILED(result)) return result;
		Name(argsUav.Get(), "Indirect arguments UAV");

		groupCount_ = spatial ? tree.roots : gc;
		spatialRecords_ = static_cast<uint32_t>(tree.nodes.size());
		instanceCount_ = ic;
		drawCount_ = dc;
		groupSRV_ = std::move(group);
		instanceSRV_ = std::move(instance);
		drawsSRV_ = std::move(draw);
		groupResultSRV_ = std::move(groupResult);
		visibleSRV_ = std::move(visible);
		groupsUAV_ = std::move(groupUav);
		visibleUAV_ = std::move(visibleUav);
		args_ = std::move(args);
		memberSRV_ = std::move(memberSRV);
		argsUAV_ = std::move(argsUav);
		hidden_.Reset();
		return S_OK;
	}

	HRESULT Culling::UploadOcclusion(std::span<const Instance> instances, std::span<const uint32_t> members, const wchar_t* shader)
	{
		epoch_ = pass_ = 0;
		if (!device_ || layout_ != Layout::Packets || !shader || instances.empty() || instances.size() > MaxRecords ||
		    members.empty() || members.size() > 4096)
			return E_INVALIDARG;
		size_t i = 0;
		for (size_t g = 0; g < members.size(); ++g) {
			if (members[g] < 2 || members[g] > 63 || members[g] > instances.size() - i)
				return E_INVALIDARG;
			for (size_t j = 0; j < members[g]; ++j, ++i) {
				const auto& leaf = instances[i];
				if (leaf.group != g || leaf.draw != i)
					return E_INVALIDARG;
				for (int axis = 0; axis < 3; ++axis)
					if (!std::isfinite(leaf.bounds.min[axis]) || !std::isfinite(leaf.bounds.max[axis]) ||
					    leaf.bounds.min[axis] > leaf.bounds.max[axis])
						return E_INVALIDARG;
			}
		}
		if (i != instances.size())
			return E_INVALIDARG;
		if (!countHidden_) {
			ComPtr<ID3DBlob> bytecode, messages;
			HRESULT hr = D3DCompileFromFile(shader, nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE, "CountHidden", "cs_5_0",
				D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS,
				0, &bytecode, &messages);
			if (messages)
				OutputDebugStringA(static_cast<const char*>(messages->GetBufferPointer()));
			if (FAILED(hr)) return hr;
			hr = device_->CreateComputeShader(bytecode->GetBufferPointer(), bytecode->GetBufferSize(), nullptr, &countHidden_);
			if (FAILED(hr)) return hr;
			Name(countHidden_.Get(), "CountHidden");
		}
		ComPtr<ID3D11ShaderResourceView> leaves, counts;
		ComPtr<ID3D11UnorderedAccessView> out;
		const auto ic = static_cast<UINT>(instances.size());
		const auto gc = static_cast<UINT>(members.size());
		HRESULT hr = Structured(device_.Get(), "Packet leaves", ic, sizeof(Instance), instances.data(), &leaves);
		if (FAILED(hr)) return hr;
		hr = Structured(device_.Get(), "Occluded leaf counts", gc, sizeof(UINT), nullptr, &counts, &out);
		if (FAILED(hr)) return hr;
		ComPtr<ID3D11Resource> target;
		out->GetResource(&target);
		ComPtr<ID3D11Buffer> buffer;
		hr = target.As(&buffer);
		if (FAILED(hr)) return hr;
		groupCount_ = gc;
		instanceCount_ = ic;
		drawCount_ = spatialRecords_ = 0;
		groupSRV_.Reset();
		drawsSRV_.Reset();
		groupResultSRV_.Reset();
		visibleSRV_.Reset();
		visibleUAV_.Reset();
		memberSRV_.Reset();
		args_.Reset();
		argsUAV_.Reset();
		instanceSRV_ = std::move(leaves);
		groupsUAV_ = std::move(out);
		hidden_ = std::move(buffer);
		return S_OK;
	}

	HRESULT Culling::ResizePyramid(UINT width, UINT height)
	{
		if (pyramidWidth_ == width && pyramidHeight_ == height)
			return S_OK;

		UINT levels = 1;
		for (UINT extent = (std::max)(width, height); extent > 1; extent >>= 1)
			++levels;
		const D3D11_TEXTURE2D_DESC desc{ width, height, levels, 1, DXGI_FORMAT_R32_FLOAT,
			{ 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0 };
		ComPtr<ID3D11Texture2D> texture;
		HRESULT result = device_->CreateTexture2D(&desc, nullptr, &texture);
		if (FAILED(result)) return result;
		Name(texture.Get(), "Depth pyramid");

		ComPtr<ID3D11ShaderResourceView> pyramid;
		result = device_->CreateShaderResourceView(texture.Get(), nullptr, &pyramid);
		if (FAILED(result)) return result;
		Name(pyramid.Get(), "Depth pyramid SRV");

		std::vector<ComPtr<ID3D11ShaderResourceView>> srvs(levels);
		std::vector<ComPtr<ID3D11UnorderedAccessView>> uavs(levels);
		for (UINT mip = 0; mip < levels; ++mip) {
			D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
			srv.Format = desc.Format;
			srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			srv.Texture2D = { mip, 1 };
			result = device_->CreateShaderResourceView(texture.Get(), &srv, &srvs[mip]);
			if (FAILED(result)) return result;
			Name(srvs[mip].Get(), "Depth mip SRV");

			D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
			uav.Format = desc.Format;
			uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
			uav.Texture2D.MipSlice = mip;
			result = device_->CreateUnorderedAccessView(texture.Get(), &uav, &uavs[mip]);
			if (FAILED(result)) return result;
			Name(uavs[mip].Get(), "Depth mip UAV");
		}

		pyramidWidth_ = width;
		pyramidHeight_ = height;
		pyramidSRV_ = std::move(pyramid);
		mipSRVs_ = std::move(srvs);
		mipUAVs_ = std::move(uavs);
		return S_OK;
	}

	HRESULT Culling::Execute(ID3D11DeviceContext* context, const Frame& frame, ID3D11ShaderResourceView* depth,
		uint64_t epoch, uint64_t pass)
	{
		epoch_ = pass_ = 0;
		if (!device_ || (!args_ && !hidden_))
			return E_UNEXPECTED;
		if (!context || !frame.width || !frame.height ||
			frame.width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
			frame.height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
			!std::isfinite(frame.minimumPixels) || !std::isfinite(frame.depthBias) ||
			!std::all_of(frame.worldOrigin, frame.worldOrigin + 3, [](float x) { return std::isfinite(x); }))
			return E_INVALIDARG;

		ComPtr<ID3D11Device> contextDevice;
		context->GetDevice(&contextDevice);
		if (contextDevice.Get() != device_.Get())
			return E_INVALIDARG;

		ComputeState saved(context);
		ID3D11ShaderResourceView* noSrvs[6]{};
		ID3D11UnorderedAccessView* noUavs[4]{};
		context->CSSetShaderResources(0, 6, noSrvs);
		context->CSSetUnorderedAccessViews(0, 4, noUavs, nullptr);

		FrameConstants constants{};
		std::copy_n(frame.worldToClip, 16, constants.matrix);
		constants.width = frame.width;
		constants.height = frame.height;
		constants.minimumPixels = frame.minimumPixels;
		constants.depthBias = frame.depthBias;
		constants.groupCount = groupCount_;
		constants.instanceCount = instanceCount_;
		constants.drawCount = drawCount_;
		constants.reverseZ = frame.reverseZ;
		const auto viewport = RasterViewport(frame);
		constants.viewport[0] = viewport.subpixelX;
		constants.viewport[1] = viewport.subpixelY;
		constants.viewport[2] = viewport.width;
		constants.viewport[3] = viewport.height;
		constants.depthX = viewport.x;
		constants.depthY = viewport.y;
		constants.minDepth = viewport.minDepth;
		constants.maxDepth = viewport.maxDepth;
		std::copy_n(frame.worldOrigin, 3, constants.origin);
		ID3D11Buffer* buffers[] = { frameCB_.Get(), reduceCB_.Get() };
		context->CSSetConstantBuffers(0, 2, buffers);

		if (CompatibleDepth(depth, frame, depthDiagnostics_)) {
			depthDiagnostics_.error = ResizePyramid(frame.width, frame.height);
			if (SUCCEEDED(depthDiagnostics_.error)) {
				context->CSSetShaderResources(5, 1, &depth);
				ComPtr<ID3D11ShaderResourceView> bound;
				context->CSGetShaderResources(5, 1, &bound);
				depthDiagnostics_.status = bound ? "active" : "depth SRV binding blocked";
				if (bound)
					constants.mipCount = static_cast<UINT>(mipSRVs_.size());
			} else {
				depthDiagnostics_.status = "depth pyramid allocation failed";
			}
		}
		usedDepth_ = constants.mipCount != 0;
		context->UpdateSubresource(frameCB_.Get(), 0, nullptr, &constants, 0, 0);

		if (constants.mipCount) {
			context->CSSetShader(depthCopy_.Get(), nullptr, 0);
			context->CSSetUnorderedAccessViews(3, 1, mipUAVs_[0].GetAddressOf(), nullptr);
			context->Dispatch((frame.width + 7) / 8, (frame.height + 7) / 8, 1);
			context->CSSetShaderResources(5, 1, noSrvs);
			context->CSSetUnorderedAccessViews(3, 1, noUavs, nullptr);
			context->CSSetShader(reduce_.Get(), nullptr, 0);
			UINT width = frame.width, height = frame.height;
			for (UINT mip = 1; mip < constants.mipCount; ++mip) {
				const UINT nextWidth = (std::max)(1u, width >> 1);
				const UINT nextHeight = (std::max)(1u, height >> 1);
				const UINT sizes[] = { width, height, nextWidth, nextHeight };
				context->UpdateSubresource(reduceCB_.Get(), 0, nullptr, sizes, 0, 0);
				context->CSSetShaderResources(5, 1, mipSRVs_[mip - 1].GetAddressOf());
				context->CSSetUnorderedAccessViews(3, 1, mipUAVs_[mip].GetAddressOf(), nullptr);
				context->Dispatch((nextWidth + 7) / 8, (nextHeight + 7) / 8, 1);
				context->CSSetShaderResources(5, 1, noSrvs);
				context->CSSetUnorderedAccessViews(3, 1, noUavs, nullptr);
				width = nextWidth;
				height = nextHeight;
			}
		}

		ID3D11ShaderResourceView* srvs[] = {
			groupSRV_.Get(), instanceSRV_.Get(), drawsSRV_.Get(), nullptr,
			constants.mipCount ? pyramidSRV_.Get() : nullptr
		};
		context->CSSetShaderResources(0, 5, srvs);
		if (hidden_) {
			if (!constants.mipCount || !epoch || !pass || !usedDepth_ || frame.minimumPixels != 0.f)
				return S_FALSE;
			constexpr UINT reset[4]{};
			context->ClearUnorderedAccessViewUint(groupsUAV_.Get(), reset);
			context->CSSetShader(countHidden_.Get(), nullptr, 0);
			context->CSSetUnorderedAccessViews(1, 1, groupsUAV_.GetAddressOf(), nullptr);
			context->Dispatch((instanceCount_ + Threads - 1) / Threads, 1, 1);
			context->CSSetUnorderedAccessViews(1, 1, noUavs, nullptr);
			context->CSSetShaderResources(0, 5, noSrvs);
			epoch_ = epoch;
			pass_ = pass;
			return S_OK;
		}
		context->CSSetShader(reset_.Get(), nullptr, 0);
		context->CSSetUnorderedAccessViews(0, 1, argsUAV_.GetAddressOf(), nullptr);
		context->Dispatch((drawCount_ + Threads - 1) / Threads, 1, 1);

		if (layout_ == Layout::Flat) {
			constexpr UINT keep[] = { 1u, 1u, 1u, 1u };
			context->ClearUnorderedAccessViewUint(groupsUAV_.Get(), keep);
		} else {
			context->CSSetShader(groups_.Get(), nullptr, 0);
			context->CSSetUnorderedAccessViews(1, 1, groupsUAV_.GetAddressOf(), nullptr);
			context->Dispatch((groupCount_ + Threads - 1) / Threads, 1, 1);
		}

		context->CSSetShader(instances_.Get(), nullptr, 0);
		context->CSSetUnorderedAccessViews(1, 1, noUavs, nullptr);
		context->CSSetShaderResources(3, 1, groupResultSRV_.GetAddressOf());
		context->CSSetUnorderedAccessViews(2, 1, visibleUAV_.GetAddressOf(), nullptr);
		context->Dispatch((instanceCount_ + Threads - 1) / Threads, 1, 1);
		context->CSSetUnorderedAccessViews(0, 4, noUavs, nullptr);
		context->CSSetShaderResources(0, 6, noSrvs);
		epoch_ = epoch;
		pass_ = pass;
		return S_OK;
	}
}
