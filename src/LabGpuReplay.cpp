#include "LabGpuReplay.h"

#include "LabCulling.h"
#include "LabDepthFrame.h"

#include <nlohmann/json.hpp>

#ifndef LAB_CULLING_STANDALONE
#include <spdlog/spdlog.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <fstream>
#include <future>
#include <chrono>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace Util
{
	void SetResourceName(ID3D11DeviceChild*, const char*, ...);
}

namespace LabGpuReplay
{
	namespace
	{
		using Microsoft::WRL::ComPtr;
		using namespace LabCulling;
		using DrawArgs = D3D11_DRAW_INDEXED_INSTANCED_INDIRECT_ARGS;

		struct Request
		{
			std::filesystem::path manifest, shader;
			uint32_t frames;
			float minimumPixels;
			bool saveDepth;
		};

		struct Slot
		{
			ComPtr<ID3D11Buffer> args, indices;
			ComPtr<ID3D11Texture2D> depth;
			ComPtr<ID3D11Query> ready;
			Frame camera{};
			DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
			std::string depthStatus;
			uint32_t textureWidth = 0, textureHeight = 0;
			uint32_t frame = 0;
			uint32_t age = 0;
		};

		struct Capture
		{
			Request request;
			Report report;
			std::vector<Group> groups;
			std::vector<Instance> instances;
			std::vector<Draw> draws;
			Culling culling;
			std::array<Slot, 2> slots;
			uint32_t frame = 0;
			uint32_t queued = 0;
			std::future<std::string> writer;
		};

		std::mutex mutex;
		std::atomic_bool busy{ false };
		std::optional<Request> request;
		std::optional<Report> completed;
		std::optional<Capture> active;  // Render thread only.

		void Check(HRESULT result, const char* operation)
		{
			if (FAILED(result))
				throw std::runtime_error(std::string(operation) + " HRESULT " + std::to_string(static_cast<uint32_t>(result)));
		}

		void Publish()
		{
			std::sort(active->report.samples.begin(), active->report.samples.end(),
				[](const Sample& a, const Sample& b) { return a.frame < b.frame; });
			std::scoped_lock lock(mutex);
			completed = std::move(active->report);
			active.reset();
			busy = false;
		}

		Bounds WorldBounds(const nlohmann::json& member)
		{
			const auto center = member.at("center").get<std::array<float, 3>>();
			const double radius = member.at("radius").get<double>();
			if (!std::isfinite(radius) || radius < 0)
				throw std::runtime_error("invalid manifest radius");

			Bounds bounds{};
			for (size_t axis = 0; axis < 3; ++axis) {
				if (!std::isfinite(center[axis]))
					throw std::runtime_error("invalid manifest center");
				// Round outwards to keep the archived world-space sphere enclosed.
				bounds.min[axis] = std::nextafter(static_cast<float>(center[axis] - radius), -std::numeric_limits<float>::infinity());
				bounds.max[axis] = std::nextafter(static_cast<float>(center[axis] + radius), std::numeric_limits<float>::infinity());
			}
			return bounds;
		}

		void LoadManifest(Capture& capture)
		{
			std::ifstream stream(capture.request.manifest);
			if (!stream)
				throw std::runtime_error("cannot open LodBatches.json");
			const auto doc = nlohmann::json::parse(stream);
			const auto version = doc.at("version").get<uint32_t>();
			if ((version != 1 && version != 2) || doc.at("world") != "Tamriel" ||
				(version == 2 && doc.at("visibility") != "all-members-full-per-pass"))
				throw std::runtime_error("unsupported LodBatches.json");
			const auto& packets = doc.at("groups");
			if (!packets.is_array() || packets.empty() || packets.size() > 20000)
				throw std::runtime_error("invalid packet count");
			for (const auto& packet : packets) {
				const auto& leaves = packet.at("members");
				if (!leaves.is_array() || leaves.empty() || capture.instances.size() + leaves.size() > 100000)
					throw std::runtime_error("invalid manifest member count");
				const auto group = static_cast<uint32_t>(capture.groups.size());
				Bounds combined = WorldBounds(leaves.front());
				UINT firstIndex = 0;
				for (const auto& leaf : leaves) {
					const auto bounds = WorldBounds(leaf);
					const auto triangles = leaf.at("triangles").get<uint32_t>();
					if (!triangles || triangles > 65535)
						throw std::runtime_error("invalid triangle count");
					const auto indexCount = triangles * 3;
					const auto id = static_cast<uint32_t>(capture.instances.size());
					capture.draws.push_back({ indexCount, firstIndex, 0, id, 1 });
					capture.instances.push_back({ bounds, group, id });
					firstIndex += indexCount;
					for (size_t axis = 0; axis < 3; ++axis) {
						combined.min[axis] = (std::min)(combined.min[axis], bounds.min[axis]);
						combined.max[axis] = (std::max)(combined.max[axis], bounds.max[axis]);
					}
				}
				if (firstIndex != packet.at("triangles").get<uint32_t>() * 3ull)
					throw std::runtime_error("packet triangle count does not match members");
				capture.groups.push_back({ combined });
			}
			capture.report.groups = static_cast<uint32_t>(capture.groups.size());
			capture.report.instances = static_cast<uint32_t>(capture.instances.size());
		}

		void StagingBuffer(ID3D11Device* device, ID3D11Buffer* source, const char* name, ID3D11Buffer** out)
		{
			D3D11_BUFFER_DESC desc{};
			source->GetDesc(&desc);
			desc = { desc.ByteWidth, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0 };
			Check(device->CreateBuffer(&desc, nullptr, out), "create replay staging buffer");
			Util::SetResourceName(*out, "LabGpuReplay::%s", name);
		}

		ComPtr<ID3D11Buffer> IndicesBuffer(const Capture& capture)
		{
			ComPtr<ID3D11Resource> resource;
			capture.culling.VisibleIndices()->GetResource(&resource);
			ComPtr<ID3D11Buffer> buffer;
			Check(resource.As(&buffer), "get compacted buffer");
			return buffer;
		}

		void Setup(ID3D11Device* device, Capture& capture)
		{
			LoadManifest(capture);
			Check(capture.culling.Initialize(device, capture.request.shader.c_str()), "initialize culling");
			Check(capture.culling.Upload(capture.groups, capture.instances, capture.draws), "upload manifest");
			const auto indices = IndicesBuffer(capture);
			for (auto& slot : capture.slots) {
				const D3D11_QUERY_DESC query{ D3D11_QUERY_EVENT, 0 };
				Check(device->CreateQuery(&query, &slot.ready), "create readback event");
				Util::SetResourceName(slot.ready.Get(), "LabGpuReplay::Readback event");
				StagingBuffer(device, capture.culling.IndirectArgs(), "Indirect arguments staging", &slot.args);
				StagingBuffer(device, indices.Get(), "Visible indices staging", &slot.indices);
			}
		}

		void CopyDepth(ID3D11Device* device, ID3D11DeviceContext* context, Slot& slot, ID3D11ShaderResourceView* srv)
		{
			D3D11_SHADER_RESOURCE_VIEW_DESC view{};
			srv->GetDesc(&view);
			slot.format = view.Format;
			ComPtr<ID3D11Resource> source;
			srv->GetResource(&source);
			ComPtr<ID3D11Texture2D> texture;
			Check(source.As(&texture), "get replay depth texture");
			D3D11_TEXTURE2D_DESC desc{};
			texture->GetDesc(&desc);
			D3D11_TEXTURE2D_DESC old{};
			if (slot.depth)
				slot.depth->GetDesc(&old);
			if (old.Width != desc.Width || old.Height != desc.Height || old.Format != desc.Format) {
				desc.MipLevels = 1;
				desc.Usage = D3D11_USAGE_STAGING;
				desc.BindFlags = 0;
				desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
				desc.MiscFlags = 0;
				Check(device->CreateTexture2D(&desc, nullptr, slot.depth.ReleaseAndGetAddressOf()), "create staging depth");
				Util::SetResourceName(slot.depth.Get(), "LabGpuReplay::Depth staging");
			}
			context->CopySubresourceRegion(slot.depth.Get(), 0, 0, 0, 0, source.Get(), 0, nullptr);
		}

		void Queue(ID3D11Device* device, ID3D11DeviceContext* context, Capture& capture, Slot& slot, const Frame& frame,
			ID3D11ShaderResourceView* depth, const DepthInput& input)
		{
			slot.camera = frame;
			slot.camera.minimumPixels = capture.request.minimumPixels;
			Check(capture.culling.Execute(context, slot.camera, input.unavailableReason ? nullptr : depth), "execute culling");
			const auto& diagnostics = capture.culling.LastDepthDiagnostics();
			slot.depthStatus = input.unavailableReason ? input.unavailableReason : diagnostics.status;
#ifndef LAB_CULLING_STANDALONE
			spdlog::info("LabGpuReplay depth frame={} status={} viewports={} raster=({},{} {}x{}) crop=({},{} {}x{}) "
						 "texture={}x{} DR=({}, {}) format={} samples={} mip={} reverseZ={} depthRange=[{},{}] error={:#x}",
				capture.frame, slot.depthStatus, input.viewportCount, input.x, input.y, input.width, input.height,
				frame.viewport.x, frame.viewport.y, frame.width, frame.height,
				diagnostics.width ? diagnostics.width : input.textureWidth,
				diagnostics.height ? diagnostics.height : input.textureHeight,
				input.dynamicScaleX, input.dynamicScaleY, static_cast<uint32_t>(diagnostics.format),
				diagnostics.samples, diagnostics.mip, frame.reverseZ,
				frame.viewport.minDepth, frame.viewport.maxDepth, static_cast<uint32_t>(diagnostics.error));
#endif
			slot.format = DXGI_FORMAT_UNKNOWN;
			slot.textureWidth = diagnostics.width;
			slot.textureHeight = diagnostics.height;
			if (capture.culling.UsedDepth())
				CopyDepth(device, context, slot, depth);
			context->CopyResource(slot.args.Get(), capture.culling.IndirectArgs());
			context->CopyResource(slot.indices.Get(), IndicesBuffer(capture).Get());
			context->End(slot.ready.Get());
			slot.frame = capture.frame;
			slot.age = 0;
			++capture.queued;
		}

		class ReadMap
		{
		public:
			ReadMap(ID3D11DeviceContext* context, ID3D11Resource* resource) : context_(context), resource_(resource)
			{
				Check(context_->Map(resource_, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &data), "map replay staging resource");
			}
			~ReadMap() { context_->Unmap(resource_, 0); }
			ReadMap(const ReadMap&) = delete;
			ReadMap& operator=(const ReadMap&) = delete;

			D3D11_MAPPED_SUBRESOURCE data{};

		private:
			ID3D11DeviceContext* context_;
			ID3D11Resource* resource_;
		};

		template<typename T>
		T Unpack(const char* data)
		{
			T value;
			std::memcpy(&value, data, sizeof(value));
			return value;
		}

		std::vector<float> DecodeDepth(ID3D11DeviceContext* context, Slot& slot)
		{
			if (slot.format == DXGI_FORMAT_UNKNOWN)
				return {};
			const UINT width = slot.camera.width, height = slot.camera.height;
			std::vector<float> depth(static_cast<size_t>(width) * height);
			ReadMap mapped(context, slot.depth.Get());
			const auto* pixels = static_cast<const char*>(mapped.data.pData);
			for (UINT y = 0; y < height; ++y) {
				const char* row = pixels + static_cast<size_t>(y + slot.camera.viewport.y) * mapped.data.RowPitch;
				auto* output = depth.data() + static_cast<size_t>(y) * width;
				switch (slot.format) {
				case DXGI_FORMAT_R32_FLOAT:
					std::memcpy(output, row + slot.camera.viewport.x * 4, static_cast<size_t>(width) * sizeof(float));
					break;
				case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
					for (UINT x = 0; x < width; ++x)
						output[x] = Unpack<float>(row + (x + slot.camera.viewport.x) * 8);
					break;
				case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
					for (UINT x = 0; x < width; ++x)
						output[x] = static_cast<float>(Unpack<uint32_t>(row + (x + slot.camera.viewport.x) * 4) & 0x00ffffff) / 16777215.0f;
					break;
				case DXGI_FORMAT_R16_UNORM:
					for (UINT x = 0; x < width; ++x)
						output[x] = static_cast<float>(Unpack<uint16_t>(row + (x + slot.camera.viewport.x) * 2)) / 65535.0f;
					break;
				default:
					throw std::runtime_error("unexpected depth format");
				}
			}
			return depth;
		}


		std::string WriteDepth(const LabDepthFrame::Header& header, std::vector<float> depth)
		{
			const auto time = std::chrono::system_clock::now().time_since_epoch().count();
			const auto name = std::string("LabDepth-") + std::to_string(GetCurrentProcessId()) +
				"-" + std::to_string(time) + ".ldf";
#ifndef LAB_CULLING_STANDALONE
			const auto directory = logger::log_directory();
			if (!directory)
				throw std::runtime_error("SKSE log directory unavailable");
			const auto path = *directory / name;
#else
			const auto path = std::filesystem::current_path() / name;
#endif
			auto temporary = path;
			temporary += ".partial";
			try {
				std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
				out.exceptions(std::ios::badbit | std::ios::failbit);
				out.write(reinterpret_cast<const char*>(&header), sizeof(header));
				out.write(reinterpret_cast<const char*>(depth.data()),
					static_cast<std::streamsize>(depth.size() * sizeof(float)));
				out.close();
				std::filesystem::rename(temporary, path);
			} catch (...) {
				std::error_code ignored;
				std::filesystem::remove(temporary, ignored);
				throw;
			}
			return path.string();
		}

		void StartDepthExport(Capture& capture, const Slot& slot, std::vector<float> depth)
		{
			const auto& frame = slot.camera;
			LabDepthFrame::Header header{};
			header.cropWidth = frame.width;
			header.cropHeight = frame.height;
			header.textureWidth = slot.textureWidth;
			header.textureHeight = slot.textureHeight;
			header.cropX = frame.viewport.x;
			header.cropY = frame.viewport.y;
			header.reverseZ = frame.reverseZ;
			header.dxgiFormat = static_cast<uint32_t>(slot.format);
			header.groups = capture.report.groups;
			header.instances = capture.report.instances;
			std::copy_n(frame.worldToClip, 16, header.matrix);
			std::copy_n(frame.worldOrigin, 3, header.worldOrigin);
			header.subpixelX = frame.viewport.subpixelX;
			header.subpixelY = frame.viewport.subpixelY;
			header.viewportWidth = frame.viewport.width > 0 ? frame.viewport.width : static_cast<float>(frame.width);
			header.viewportHeight = frame.viewport.height > 0 ? frame.viewport.height : static_cast<float>(frame.height);
			header.minDepth = frame.viewport.minDepth;
			header.maxDepth = frame.viewport.maxDepth;
			header.depthBias = frame.depthBias;
			header.minimumPixels = frame.minimumPixels;
			capture.writer = std::async(std::launch::async, WriteDepth, header, std::move(depth));
		}

		Sample Compare(ID3D11DeviceContext* context, Capture& capture, Slot& slot)
		{
			auto depth = DecodeDepth(context, slot);
			ReadMap arguments(context, slot.args.Get());
			ReadMap indices(context, slot.indices.Get());
			const auto* args = static_cast<const DrawArgs*>(arguments.data.pData);
			const auto* visible = static_cast<const UINT*>(indices.data.pData);
			Sample sample{};
			sample.frame = slot.frame;
			sample.usedDepth = !depth.empty();
			sample.depthStatus = slot.depthStatus;
			for (UINT i = 0; i < capture.instances.size(); ++i) {
				const auto& draw = capture.draws[i];
				const auto& gpu = args[i];
				const auto leafVisible = ReferenceVisible(capture.instances[i].bounds, slot.camera, depth);
				const auto gpuVisible = gpu.InstanceCount == 1 && visible[draw.visibleBase] == i;
				if (gpu.IndexCountPerInstance != draw.indexCount || gpu.StartIndexLocation != draw.startIndex ||
					gpu.BaseVertexLocation != draw.baseVertex || gpu.StartInstanceLocation != 0 ||
					(gpu.InstanceCount != 0 && !gpuVisible))
					++sample.invalidOutput;
				sample.gpuVisible += gpuVisible;
				sample.cpuVisible += leafVisible;
				if (leafVisible && !gpuVisible)
					sample.falseRejects.push_back(i);
			}
			if (capture.request.saveDepth) {
				if (depth.empty())
					capture.report.error = "No depth exported: " + slot.depthStatus;
				else
					StartDepthExport(capture, slot, std::move(depth));
			}
			return sample;
		}

		void Collect(ID3D11DeviceContext* context, Capture& capture, Slot& slot)
		{
			if (!slot.frame)
				return;
			BOOL ready = FALSE;
			const HRESULT result = context->GetData(slot.ready.Get(), &ready, sizeof(ready), D3D11_ASYNC_GETDATA_DONOTFLUSH);
			Check(result, "poll replay readback");
			if (result == S_OK && ready) {
				capture.report.samples.push_back(Compare(context, capture, slot));
				slot.frame = 0;
			} else if (++slot.age > 120) {
				throw std::runtime_error("GPU replay readback timed out");
			}
		}
	}

	bool Arm(std::filesystem::path manifest, std::filesystem::path shader, uint32_t frames, float minimumPixels, bool saveDepth)
	{
		if (manifest.empty() || shader.empty() || !frames || frames > 32 || (saveDepth && frames != 1) || !std::isfinite(minimumPixels) || minimumPixels < 0)
			return false;
		std::scoped_lock lock(mutex);
		if (busy)
			return false;
		busy = true;
		request = Request{ std::move(manifest), std::move(shader), frames, minimumPixels, saveDepth };
		return true;
	}

	bool Busy() noexcept
	{
		return busy.load();
	}

	std::optional<Report> Read()
	{
		std::scoped_lock lock(mutex);
		return completed;
	}

	void RunFrame(ID3D11DeviceContext* context, const Frame& frame, ID3D11ShaderResourceView* depth, const DepthInput& input)
	{
		if (!context || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
			return;

		bool initialize = false;
		if (!active) {
			std::scoped_lock lock(mutex);
			if (!request)
				return;
			active.emplace();
			active->request = std::move(*request);
			request.reset();
			initialize = true;
		}

		auto& capture = *active;
		try {
			ComPtr<ID3D11Device> device;
			context->GetDevice(&device);
			if (initialize) {
				capture.report.framesRequested = capture.request.frames;
				Setup(device.Get(), capture);
			}

			++capture.frame;
			for (auto& slot : capture.slots)
				Collect(context, capture, slot);
			if (capture.queued == capture.request.frames) {
				if (capture.report.samples.size() == capture.queued) {
					if (capture.writer.valid()) {
						if (capture.writer.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
							return;
						capture.report.depthFile = capture.writer.get();
					}
					Publish();
				}
				return;
			}
			auto slot = std::find_if(capture.slots.begin(), capture.slots.end(), [](const Slot& s) { return s.frame == 0; });
			if (slot != capture.slots.end())
				Queue(device.Get(), context, capture, *slot, frame, depth, input);
			else
				++capture.report.missedSamples;
		} catch (const std::exception& e) {
			capture.report.error = e.what();
			Publish();
		}
	}
}
