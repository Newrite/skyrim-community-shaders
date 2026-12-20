#pragma once

#include <d3d11_1.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <memory>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

// Single-use diagnostic for a real bucket. No executable shader changes,
// argument rewrites, extra draws, or reads of previous-frame visibility.
namespace GrassCapture
{
	using Microsoft::WRL::ComPtr;
	using Json = nlohmann::json;
	using Device = ID3D11Device;
	using Context = ID3D11DeviceContext;
	using Buffer = ID3D11Buffer;
	using Texture = ID3D11Texture2D;
	using Clock = std::chrono::steady_clock;
	using Bytes = std::vector<uint8_t>;

	struct Chunk
	{
		ComPtr<Buffer> staging;
		Bytes bytes;
		UINT start{}, span{};

		bool Copy(Device* device, Context* ctx, Buffer* source, uint64_t& budget, UINT first = 0, UINT requested = 0)
		{
			if (!source)
				return false;
			D3D11_BUFFER_DESC desc{};
			source->GetDesc(&desc);
			if (!desc.ByteWidth || first >= desc.ByteWidth || requested > desc.ByteWidth - first ||
				desc.ByteWidth > budget || desc.ByteWidth > (128u << 20))
				return false;
			start = first;
			span = requested ? requested : desc.ByteWidth - first;
			// Constant buffers cannot be copied partially using CopySubresourceRegion.
			D3D11_BUFFER_DESC cpu{ desc.ByteWidth, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0 };
			if (FAILED(device->CreateBuffer(&cpu, nullptr, staging.GetAddressOf())))
				return false;
			ctx->CopyResource(staging.Get(), source);
			budget -= desc.ByteWidth;
			return true;
		}

		bool Read(Context* ctx)
		{
			bytes.resize(span);
			D3D11_MAPPED_SUBRESOURCE map{};
			if (ctx->Map(staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &map) != S_OK)
				return false;
			std::memcpy(bytes.data(), static_cast<const uint8_t*>(map.pData) + start, span);
			ctx->Unmap(staging.Get(), 0);
			staging.Reset();
			return true;
		}

		uint32_t Word(size_t offset) const
		{
			uint32_t out{};
			std::memcpy(&out, bytes.data() + offset, 4);
			return out;
		}
	};

	struct Image
	{
		ComPtr<Texture> staging;
		UINT width{}, height{}, format{}, unit{};

		bool Copy(Device* device, Context* ctx, uint64_t& budget)
		{
			ComPtr<ID3D11DepthStencilView> depth;
			ctx->OMGetRenderTargets(0, nullptr, depth.GetAddressOf());
			if (!depth)
				return false;
			ComPtr<ID3D11Resource> res;
			ComPtr<Texture> input;
			depth->GetResource(res.GetAddressOf());
			if (!res || FAILED(res.As(&input)))
				return false;
			D3D11_TEXTURE2D_DESC desc{};
			input->GetDesc(&desc);
			width = desc.Width;
			height = desc.Height;
			format = static_cast<UINT>(desc.Format);
			if (format == DXGI_FORMAT_R24G8_TYPELESS || format == DXGI_FORMAT_R32_TYPELESS)
				unit = 4;
			else if (format == DXGI_FORMAT_R32G8X24_TYPELESS)
				unit = 8;
			else
				return false;
			const uint64_t size = uint64_t(width) * height * unit;
			if (size > budget || !size || desc.SampleDesc.Count != 1 || desc.MipLevels != 1 || desc.ArraySize != 1)
				return false;
			desc.Usage = D3D11_USAGE_STAGING;
			desc.BindFlags = desc.MiscFlags = 0;
			desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			if (FAILED(device->CreateTexture2D(&desc, nullptr, staging.GetAddressOf())))
				return false;
			budget -= size;
			ctx->CopyResource(staging.Get(), input.Get());
			return true;
		}

		bool Save(Context* ctx, std::ofstream& file)
		{
			D3D11_MAPPED_SUBRESOURCE map{};
			if (ctx->Map(staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &map) != S_OK)
				return false;
			for (UINT y = 0; y < height; ++y)
				file.write(static_cast<const char*>(map.pData) + size_t(y) * map.RowPitch, size_t(width) * unit);
			ctx->Unmap(staging.Get(), 0);
			return file.good();
		}
	};

	enum Item : size_t
	{
		Args, VS2, VS12, VS13, PS5, PS11, Vertices, Indices, Records, Instances, Groups, Classification, ColorVS12, ColorVS2, Count
	};
	inline constexpr std::array keys{ "args", "vs2", "vs12", "vs13", "ps5", "ps11", "vertices", "indices", "records", "instances",
		"groups", "classification", "color12", "color2" };
	static_assert(keys.size() == Count);

	struct Data
	{
		uint64_t budget{ 320ull << 20 };
		uint32_t stamp{}, step{}, lastPoll{}, polls{};
		std::array<Chunk, Count> items;
		std::array<Image, 3> depth;
		ComPtr<ID3D11Query> event;
		Json metadata = Json::object();

		bool State(Context* ctx, bool color)
		{
			ComPtr<ID3D11DepthStencilState> state;
			UINT ref{};
			ctx->OMGetDepthStencilState(state.GetAddressOf(), &ref);
			D3D11_DEPTH_STENCIL_DESC ds{};
			if (!state)
				return false;
			state->GetDesc(&ds);
			metadata[color ? "equal" : "write"] = Json::array({ ds.DepthEnable, static_cast<int>(ds.DepthFunc), static_cast<int>(ds.DepthWriteMask), ds.StencilEnable });
			return ds.DepthEnable && (color ?
				(ds.DepthFunc == D3D11_COMPARISON_EQUAL && ds.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ZERO) :
				(ds.DepthFunc == D3D11_COMPARISON_LESS_EQUAL && ds.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL));
		}

		const char* status = "Draw state";

		bool Constants(Device* device, ID3D11DeviceContext1* ctx, Item item, bool ps, UINT slot, UINT bytes)
		{
			status = keys[item];
			UINT first{}, count{};
			ComPtr<Buffer> buffer;
			if (ps)
				ctx->PSGetConstantBuffers1(slot, 1, buffer.GetAddressOf(), &first, &count);
			else
				ctx->VSGetConstantBuffers1(slot, 1, buffer.GetAddressOf(), &first, &count);
			D3D11_BUFFER_DESC cb{};
			if (buffer)
				buffer->GetDesc(&cb);
			metadata["buffers"][keys[item]] = Json::array({ first, count, cb.ByteWidth, bytes });
			return buffer && count >= (bytes + 15) / 16 && first < (1u << 23) &&
			       items[item].Copy(device, ctx, buffer.Get(), budget, first * 16, bytes);
		}

		bool Viewport(Context* ctx, bool color)
		{
			status = color ? "Color viewport" : "Depth viewport";
			D3D11_VIEWPORT view{};
			UINT views = 1;
			ctx->RSGetViewports(&views, &view);
			const auto xy = Json::array({ view.Width, view.Height });
			const auto range = Json::array({ view.TopLeftX, view.TopLeftY, view.MinDepth, view.MaxDepth });
			metadata[color ? "colorExtent" : "viewport"] = xy;
			metadata[color ? "colorRange" : "range"] = range;
			return views == 1 && view.Width > 0 && view.Height > 0 &&
				std::isfinite(view.TopLeftX + view.Width) && std::isfinite(view.TopLeftY + view.Height) &&
				view.MinDepth >= 0 && view.MaxDepth <= 1 && view.MinDepth < view.MaxDepth &&
				(!color || (metadata.at("viewport") == xy && metadata.at("range") == range));
		}

		bool Begin(Device* device, ID3D11DeviceContext1* ctx, uint32_t frame, uint32_t bucket, const char* name, Buffer* args, UINT offset, UINT triangles)
		{
			stamp = frame;
			status = "Depth state";
			if (!State(ctx, false))
				return false;
			status = "Event query";
			D3D11_QUERY_DESC query{ D3D11_QUERY_EVENT, 0 };
			if (FAILED(device->CreateQuery(&query, event.GetAddressOf())))
				return false;

			if (!Viewport(ctx, false))
				return false;
			metadata["frame"] = stamp;
			metadata["bucket"] = bucket;
			metadata["texture"] = name;
			status = "Depth sampler";
			ComPtr<ID3D11RasterizerState> raster;
			ctx->RSGetState(raster.GetAddressOf());
			D3D11_RASTERIZER_DESC rs{};
			if (raster)
				raster->GetDesc(&rs);
			metadata["cull"] = raster ? static_cast<UINT>(rs.CullMode) : static_cast<UINT>(D3D11_CULL_BACK);
			metadata["ccw"] = rs.FrontCounterClockwise;
			metadata["bias"] = rs.DepthBias;
			metadata["slope"] = rs.SlopeScaledDepthBias;
			metadata["clamp"] = rs.DepthBiasClamp;
			metadata["scissor"] = rs.ScissorEnable;
			ComPtr<ID3D11SamplerState> sampler;
			ctx->PSGetSamplers(0, 1, sampler.GetAddressOf());
			if (!sampler)
				return false;
			D3D11_SAMPLER_DESC ss{};
			sampler->GetDesc(&ss);
			metadata["filter"] = static_cast<UINT>(ss.Filter);
			metadata["aniso"] = ss.MaxAnisotropy;
			metadata["address"] = Json::array({ static_cast<UINT>(ss.AddressU), static_cast<UINT>(ss.AddressV), static_cast<UINT>(ss.AddressW) });
			metadata["lod"] = Json::array({ ss.MinLOD, ss.MaxLOD, ss.MipLODBias });

			ComPtr<Buffer> vb, ib;
			UINT vertexOffset{}, stride{}, indexOffset{};
			DXGI_FORMAT format{};
			ctx->IAGetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &vertexOffset);
			ctx->IAGetIndexBuffer(ib.GetAddressOf(), &format, &indexOffset);
			status = "Input layout";
			metadata["layout"] = Json::array({ static_cast<int>(format), vertexOffset, indexOffset, stride, triangles });
			if (format != DXGI_FORMAT_R16_UINT || vertexOffset || indexOffset || !stride || !triangles || triangles > 65535)
				return false;
			metadata["stride"] = stride;
			status = "Indirect arguments";
			if (!items[Args].Copy(device, ctx, args, budget, offset, 20))
				return false;
			status = "Vertex data";
			if (!items[Vertices].Copy(device, ctx, vb.Get(), budget))
				return false;
			status = "Indices";
			if (!items[Indices].Copy(device, ctx, ib.Get(), budget, 0, 6 * triangles))
				return false;
			if (!Constants(device, ctx, VS2, false, 2, 352) || !Constants(device, ctx, VS12, false, 12, 656) ||
				!Constants(device, ctx, VS13, false, 13, 96) || !Constants(device, ctx, PS5, true, 5, 592) ||
				!Constants(device, ctx, PS11, true, 11, 16))
				return false;
			for (UINT i = 0; i < 4; ++i) {
				status = keys[Records + i];
				ComPtr<ID3D11ShaderResourceView> view;
				ctx->VSGetShaderResources(2 + i, 1, view.GetAddressOf());
				if (!view)
					return false;
				D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
				view->GetDesc(&desc);
				if ((desc.ViewDimension != D3D11_SRV_DIMENSION_BUFFEREX && desc.ViewDimension != D3D11_SRV_DIMENSION_BUFFER) ||
					desc.Buffer.FirstElement != 0)
					return false;
				ComPtr<ID3D11Resource> res;
				ComPtr<Buffer> buffer;
				view->GetResource(res.GetAddressOf());
				if (FAILED(res.As(&buffer)) || !items[Records + i].Copy(device, ctx, buffer.Get(), budget))
					return false;
			}
			status = "Depth surface";
			if (!depth[0].Copy(device, ctx, budget))
				return false;
			step = 1;
			return true;
		}

		bool Color(Device* device, ID3D11DeviceContext1* ctx)
		{
			if (!Viewport(ctx, true))
				return false;
			status = "Equal state";
			if (!State(ctx, true))
				return false;
			status = "Equal surface";
			if (!depth[2].Copy(device, ctx, budget) || !Constants(device, ctx, ColorVS12, false, 12, 656) ||
				!Constants(device, ctx, ColorVS2, false, 2, 352))
				return false;
			ctx->End(event.Get());
			step = 3;
			return true;
		}

		bool Save(Context* ctx, uint64_t id, const std::filesystem::path& parent)
		{
			for (auto& item : items)
				if (!item.Read(ctx))
					return false;
			const auto& args = items[Args];
			const auto count = args.Word(4);
			if (count > 200000 || !count || args.Word(8) || args.Word(12) || args.Word(16) || args.Word(0) * 2ull != items[Indices].span)
				return false;
			const auto start = items[VS13].Word(20);
			const auto base = items[VS13].Word(12);
			const auto stride = metadata.at("stride").get<UINT>();
			const auto& ib = items[Indices].bytes;
			auto& vb = items[Vertices].bytes;
			size_t vertices = 0;
			for (size_t i = 0; i < ib.size(); i += 2) {
				uint16_t index{};
				std::memcpy(&index, &ib[i], 2);
				vertices = std::max(vertices, size_t(index) + 1);
			}
			if (!vertices || !stride || vertices * stride > vb.size() || items[Classification].bytes.size() < 4)
				return false;
			vb.resize(vertices * stride);
			items[Classification].bytes.resize(4);
			auto& records = items[Records].bytes;
			auto& instances = items[Instances].bytes;
			auto& groups = items[Groups].bytes;
			if ((uint64_t(start) + count) * 16 > records.size())
				return false;
			// Retain only the live records, in order. The i-th instance and group
			// are the source pointed to by the i-th compacted record.
			Bytes selected(size_t(count) * 16), source(size_t(count) * 16), owners(size_t(count) * 24);
			for (UINT i = 0; i < count; ++i) {
				const auto at = size_t(start + i) * 16;
				const size_t instance = items[Records].Word(at);
				const size_t group = size_t(base) + (items[Records].Word(at + 4) & 0x7FFFFu);
				if ((instance + 1) * 16 > instances.size() || (group + 1) * 24 > groups.size())
					return false;
				std::memcpy(&selected[size_t(i) * 16], &records[at], 16);
				std::memcpy(&source[size_t(i) * 16], &instances[instance * 16], 16);
				std::memcpy(&owners[size_t(i) * 24], &groups[group * 24], 24);
			}
			records.swap(selected);
			instances.swap(source);
			groups.swap(owners);
			metadata["count"] = count;
			metadata["polls"] = polls;
			metadata["depth"] = Json::array({ depth[0].width, depth[0].height, depth[0].format, depth[0].unit });
			for (const auto& layer : depth)
				if (layer.width != depth[0].width || layer.height != depth[0].height || layer.format != depth[0].format)
					return false;

			const auto dir = parent / ("grass-" + std::to_string(id));
			if (!std::filesystem::exists(parent) || !std::filesystem::create_directory(dir))
				return false;

			std::ofstream out(dir / "sample.bin", std::ios::binary);
			if (!out)
				return false;
			for (size_t i = 0; i < items.size(); ++i) {
				const auto& data = items[i].bytes;
				metadata["chunks"].push_back(Json::array({ keys[i], data.size() }));
				out.write(reinterpret_cast<const char*>(data.data()), data.size());
			}
			for (auto& layer : depth)
				if (!layer.Save(ctx, out))
					return false;
			out.close();
			if (!out)
				return false;
			std::ofstream info(dir / "sample.json", std::ios::binary);
			info << metadata.dump(2);
			info.close();
			return info.good();
		}
	};

	inline std::atomic<bool> active{};
	inline std::mutex guard;
	inline std::unique_ptr<Data> data;
	inline uint64_t id{};
	inline uint32_t wanted{};
	inline Clock::time_point deadline{};
	inline std::string failure;
	inline Json summary;

	inline Json Control(const Json& args, bool loaded)
	{
		static const bool enabled = bool(std::ifstream(R"(Data\SKSE\Plugins\CommunityShaders\GrassCapture.enable)"));
		if (!loaded || !enabled)
			return { { "available", false } };

		std::scoped_lock lock(guard);
		const bool queue = args.value("action", "") == "snapshot";
		if (queue && !active) {
			if (!args.contains("bucket") || !args.at("bucket").is_number_integer() || args.at("bucket") < 0 || args.at("bucket") > 127)
				return { { "error", "Expected a bucket in [0,127]" } };
			wanted = args.at("bucket").get<uint32_t>();
			failure.clear();
			summary = nullptr;
			++id;
			deadline = Clock::now() + std::chrono::seconds(20);
			active = true;
			return { { "available", true }, { "id", id }, { "queued", true }, { "busy", true } };
		}
		return { { "available", true }, { "id", id }, { "busy", active.load() }, { "failure", failure }, { "summary", summary } };
	}

	// Only the render thread touches staging resources or calls GetData.
	inline void Finish(const char* reason)
	{
		failure = reason;
		if (data && !failure.empty())
			summary.swap(data->metadata);
		data.reset();
		active = false;
	}

	inline bool Before(Device* device, ID3D11DeviceContext1* ctx, uint32_t frame, uint32_t bucket, uint32_t descriptor,
		const char* name, Buffer* args, UINT offset, UINT triangles)
	{
		std::scoped_lock lock(guard);
		if (!active)
			return false;
		try {
			if (Clock::now() >= deadline) {
				Finish("Expired");
			} else if (data && data->step == 3) {
				if (frame == data->stamp || frame == data->lastPoll)
					return false;
				data->lastPoll = frame;
				++data->polls;
				BOOL ready{};
				const auto hr = ctx->GetData(data->event.Get(), &ready, sizeof(ready), D3D11_ASYNC_GETDATA_DONOTFLUSH);
				if (FAILED(hr)) {
					Finish("Query failed");
				} else if (hr == S_OK && ready) {
					const auto parent = std::filesystem::path(R"(S:\SkyLab\results\sessions)") / std::to_string(GetCurrentProcessId());
					if (data->Save(ctx, id, parent)) {
						summary = data->metadata;
						Finish("");
					} else {
						Finish("Readback or validation failed");
					}
				}
			} else if (data && data->stamp != frame) {
				Finish("No matching color draw");
			} else if (bucket == wanted) {
				if (!data && descriptor == 8) {
					data = std::make_unique<Data>();
					if (!data->Begin(device, ctx, frame, bucket, name, args, offset, triangles))
						Finish(data->status);
					else
						return true;
				} else if (data && data->step == 2 && descriptor == 2) {
					if (data->metadata.at("texture") != name)
						Finish("Different texture");
					else if (!data->Color(device, ctx))
						Finish(data->status);
				} else if (data && descriptor == 8) {
					Finish("Ambiguous depth draw");
				}
			}
		} catch (...) {
			Finish("Diagnostic failed");
		}
		return false;
	}

	inline void After(Device* device, Context* ctx, bool ordered)
	{
		std::scoped_lock lock(guard);
		if (!data || data->step != 1 || ordered || !data->depth[1].Copy(device, ctx, data->budget))
			Finish("Expected plain depth after draw");
		else
			data->step = 2;
	}
}
