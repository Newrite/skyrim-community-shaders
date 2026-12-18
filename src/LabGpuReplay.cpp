#include "LabGpuReplay.h"

#include "LabCulling.h"
#include "LabDepthFrame.h"

#include <nlohmann/json.hpp>

#ifndef LAB_CULLING_STANDALONE
#include "LabIndirect.h"
#include <spdlog/spdlog.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <future>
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
			uint32_t layout;
			bool frustumOnly, timing, prepass;
			uint32_t id;
			float boxPadding;
			uint64_t auditId;
		};

		struct Slot
		{
			ComPtr<ID3D11Buffer> args, indices;
			ComPtr<ID3D11Texture2D> depth;
			ComPtr<ID3D11Query> ready;
			ComPtr<ID3D11Query> start, stop, disjoint;
			std::optional<double> cpuMs;
			Frame camera{};
			DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
			std::string depthStatus;
			uint32_t textureWidth = 0, textureHeight = 0;
			uint32_t frame = 0;
			uint32_t age = 0;
			uint64_t packetEpoch{};
			std::vector<uint32_t> submitted;
		};

		struct Capture
		{
			Request request;
			Report report;
			ComPtr<ID3D11Device> owner;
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
		std::atomic_bool early{ false };
		uint32_t sequence{};
		std::atomic_bool cancel{ false };
		// Updated only on the immediate-context thread.
		uint32_t presentId{}, skippedPresents{};
		bool reachedPass{};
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
#ifndef LAB_CULLING_STANDALONE
			if (active->request.auditId)
				LabIndirect::EndPacketAudit(active->request.auditId);
#endif
			completed = std::move(active->report);
			active.reset();
			early = false;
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

		// Isolated visibility replay only. Never change the live bounds, LOD
		// residency decisions or the per-pass authority to issue a draw.
		bool ApplyStaticBox(Bounds& bounds, const nlohmann::json& member, float padding)
		{
			if (!member.contains("multibound"))
				return false;
			const auto& box = member.at("multibound");
			if (!box.is_object() || box.value("mode", 0u) != 1)
				return false;
			const auto center = box.at("center").get<std::array<double, 3>>();
			const auto extent = box.at("extent").get<std::array<double, 3>>();
			Bounds padded{};
			for (size_t axis = 0; axis < 3; ++axis) {
				const auto lo = center[axis] - extent[axis], hi = center[axis] + extent[axis];
				if (!std::isfinite(lo) || !std::isfinite(hi) || lo > hi ||
					lo < bounds.min[axis] - 0.125 || hi > bounds.max[axis] + 0.125)
					return false;
				padded.min[axis] = std::nextafter(static_cast<float>(lo - padding), -std::numeric_limits<float>::infinity());
				padded.max[axis] = std::nextafter(static_cast<float>(hi + padding), std::numeric_limits<float>::infinity());
			}
			bounds = padded;
			return true;
		}

		void LoadManifest(Capture& capture)
		{
			std::ifstream stream(capture.request.manifest);
			if (!stream)
				throw std::runtime_error("cannot open LodBatches.json");
			const auto doc = nlohmann::json::parse(stream);
			const auto version = doc.at("version").get<uint32_t>();
			if (version < 1 || version > 3 || doc.at("world") != "Tamriel" ||
				(version >= 2 && doc.at("visibility") != "all-members-full-per-pass"))
				throw std::runtime_error("unsupported LodBatches.json");
			const auto& packets = doc.at("groups");
			if (!packets.is_array() || packets.empty() || packets.size() > 20000)
				throw std::runtime_error("invalid packet count");
			// Compare the ordered, consumed geometry across layout runs. Provider
			// strings and unrelated formatting have no effect on this replay.
			capture.report.boxPadding = capture.request.boxPadding;
			uint32_t sceneKey = 2166136261u;
			const auto mix = [&](uint32_t bits) { sceneKey = (sceneKey ^ bits) * 16777619u; };
			for (const auto& packet : packets) {
				if (capture.request.auditId && packet.at("index").get<size_t>() != capture.groups.size())
					throw std::runtime_error("native packet slot differs from manifest order");
				const auto& leaves = packet.at("members");
				if (!leaves.is_array() || leaves.empty() || capture.instances.size() + leaves.size() > 100000)
					throw std::runtime_error("invalid manifest member count");
				const auto group = static_cast<uint32_t>(capture.groups.size());
				const bool tryBox = capture.request.boxPadding > 0 && version >= 2 &&
					!packet.value("alphaTest", true) && packet.value("category", "") == "other" &&
					(packet.value("lod", 0u) == 8 || packet.value("lod", 0u) == 16);
				Bounds combined{};
				UINT firstIndex = 0;
				for (const auto& leaf : leaves) {
					auto bounds = WorldBounds(leaf);
					if (tryBox && ApplyStaticBox(bounds, leaf, capture.request.boxPadding))
						++capture.report.boxMembers;
					if (!firstIndex)
						combined = bounds;
					const auto triangles = leaf.at("triangles").get<uint32_t>();
					if (!triangles || triangles > 65535)
						throw std::runtime_error("invalid triangle count");
					mix(group);
					mix(triangles);
					for (size_t axis = 0; axis < 3; ++axis) {
						mix(std::bit_cast<uint32_t>(bounds.min[axis]));
						mix(std::bit_cast<uint32_t>(bounds.max[axis]));
					}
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
			capture.report.sceneKey = sceneKey;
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
			capture.report.paired = capture.request.auditId != 0;
			if (capture.report.paired && capture.groups.size() > 4096)
				throw std::runtime_error("too many groups for packet audit");
			const auto spatial = capture.request.shader.parent_path() / L"LabSpatial.hlsl";
			capture.report.layout = capture.request.layout;
			capture.report.frustumOnly = capture.request.frustumOnly;
			capture.report.timing = capture.request.timing;
			capture.report.prepass = capture.request.prepass;
			Check(capture.culling.Initialize(device, capture.request.shader.c_str(),
				static_cast<LabCulling::Layout>(capture.request.layout), spatial.c_str()), "initialize culling");
			Check(capture.culling.Upload(capture.groups, capture.instances, capture.draws), "upload manifest");
			capture.report.roots = capture.culling.SpatialRoots();
			capture.report.spatialRecords = capture.culling.SpatialRecords();
			const auto indices = IndicesBuffer(capture);
			for (auto& slot : capture.slots) {
				if (capture.report.paired)
					slot.submitted.resize(capture.groups.size());
				const D3D11_QUERY_DESC query{ D3D11_QUERY_EVENT, 0 };
				Check(device->CreateQuery(&query, &slot.ready), "create readback event");
				Util::SetResourceName(slot.ready.Get(), "LabGpuReplay::Readback event");
				if (capture.request.timing) {
					const D3D11_QUERY_DESC timestamp{ D3D11_QUERY_TIMESTAMP, 0 };
					const D3D11_QUERY_DESC disjoint{ D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
					Check(device->CreateQuery(&timestamp, &slot.start), "create start timestamp");
					Check(device->CreateQuery(&timestamp, &slot.stop), "create stop timestamp");
					Check(device->CreateQuery(&disjoint, &slot.disjoint), "create disjoint query");
					Util::SetResourceName(slot.start.Get(), "LabGpuReplay::Start");
					Util::SetResourceName(slot.stop.Get(), "LabGpuReplay::Stop");
					Util::SetResourceName(slot.disjoint.Get(), "LabGpuReplay::Disjoint");
				}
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
			auto* source = input.unavailableReason || capture.request.frustumOnly ? nullptr : depth;
			if (slot.disjoint) {
				context->Begin(slot.disjoint.Get());
				context->End(slot.start.Get());
				const auto start = std::chrono::steady_clock::now();
				const HRESULT hr = capture.culling.Execute(context, slot.camera, source);
				slot.cpuMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
				context->End(slot.stop.Get());
				context->End(slot.disjoint.Get());
				Check(hr, "execute timed culling");
			} else {
				Check(capture.culling.Execute(context, slot.camera, source), "execute culling");
			}
			const auto& diagnostics = capture.culling.LastDepthDiagnostics();
			slot.depthStatus = capture.request.frustumOnly ? "frustum only" : input.unavailableReason ? input.unavailableReason : diagnostics.status;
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
			sample.cpuMs = slot.cpuMs;
			if (slot.disjoint) {
				constexpr UINT flags = D3D11_ASYNC_GETDATA_DONOTFLUSH;
				D3D11_QUERY_DATA_TIMESTAMP_DISJOINT stats{};
				UINT64 start{}, stop{};
				if (context->GetData(slot.disjoint.Get(), &stats, sizeof(stats), flags) == S_OK && !stats.Disjoint && stats.Frequency &&
					context->GetData(slot.start.Get(), &start, sizeof(start), flags) == S_OK &&
					context->GetData(slot.stop.Get(), &stop, sizeof(stop), flags) == S_OK && stop >= start)
					sample.gpuMs = static_cast<double>(stop - start) * 1000.0 / static_cast<double>(stats.Frequency);
			}
			sample.usedDepth = !depth.empty();
			sample.depthStatus = slot.depthStatus;
			sample.submitted.paired = capture.report.paired;
			PacketRange packet;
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
				sample.extraVisible += gpuVisible && !leafVisible;
				if (leafVisible)
					sample.cpuTriangles += draw.indexCount / 3;
				if (gpuVisible)
					sample.gpuTriangles += draw.indexCount / 3;
				if (leafVisible && !gpuVisible)
					sample.falseRejects.push_back(i);
				if (capture.report.paired) {
					const auto group = capture.instances[i].group;
					if (slot.submitted[group] && !packet.Add(draw.startIndex, draw.indexCount, gpuVisible))
						throw std::runtime_error("invalid packet member ranges");
					if (i + 1 == capture.instances.size() || capture.instances[i+1].group != group) {
						if (!packet.Finish(slot.submitted[group], sample.submitted))
							throw std::runtime_error("observed draw differs from full packet");
						packet = {};
					}
				}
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

	bool Arm(std::filesystem::path manifest, std::filesystem::path shader, uint32_t frames, float minimumPixels,
		bool saveDepth, uint32_t layout, bool frustumOnly, bool timing, bool prepass, uint32_t* captureId, float boxPadding, bool paired)
	{
		if (boxPadding != -1.f && !(boxPadding >= .125f && boxPadding <= 256.f))
			return false;
		if (layout > 2 || (frustumOnly && (saveDepth || prepass)) || (paired && (!prepass || saveDepth)))
			return false;
		if (manifest.empty() || shader.empty() || !frames || frames > 32 || (saveDepth && frames != 1) || !std::isfinite(minimumPixels) || minimumPixels < 0)
			return false;
		std::scoped_lock lock(mutex);
		if (busy)
			return false;
		if (!++sequence)
			++sequence;
		uint64_t auditId{};
		if (paired) {
#ifndef LAB_CULLING_STANDALONE
			auditId = LabIndirect::BeginPacketAudit();
#endif
			if (!auditId)
				return false;
		}
		request = Request{ std::move(manifest), std::move(shader), frames, minimumPixels, saveDepth, layout, frustumOnly, timing, prepass, sequence, boxPadding, auditId };
		if (captureId)
			*captureId = sequence;
		cancel = false;
		early = prepass;
		busy = true;
		return true;
	}

	bool Cancel(uint32_t captureId) noexcept
	{
		std::scoped_lock lock(mutex);
		if (!captureId || captureId != sequence || !busy)
			return false;
		cancel = true;
		return true;
	}

	void OnPresent()
	{
		if (!busy)
			return;
#ifndef LAB_CULLING_STANDALONE
		// All opaque draws have been issued and the next epoch has not begun.
		// Save just the confirmed per-packet index counts for async readback.
		if (active && active->request.auditId && !cancel) {
			for (auto& slot : active->slots) {
				if (!slot.packetEpoch)
					continue;
				std::ranges::fill(slot.submitted, 0u);
				if (!LabIndirect::SnapshotPacketAudit(active->request.auditId, slot.packetEpoch, slot.submitted)) {
					active->report.error = "missing, stale or ambiguous opaque packet epoch";
					Publish();
					return;
				}
				slot.packetEpoch = 0;
			}
		}
#endif
		// No deferred pass is guaranteed in menus. Count consecutive Presents
		// without a matching source, independently of the D3D query timeout.
		uint32_t id{};
		{
			std::scoped_lock lock(mutex);
			id = sequence;
		}
		if (id != presentId || reachedPass)
			skippedPresents = 0;
		presentId = id;
		reachedPass = false;
		if (!cancel && ++skippedPresents <= 120)
			return;
		// Destroying a future for an active export would block Present.
		if (active && active->writer.valid() &&
			active->writer.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
			return;
		if (!active) {
			std::scoped_lock lock(mutex);
			if (!request)
				return;
			active.emplace();
			active->request.auditId = request->auditId;
			active->report.id = request->id;
			active->report.framesRequested = request->frames;
			request.reset();
		}
		active->report.error = cancel ? "GPU replay cancelled" : "no matching deferred pass for 120 Presents";
		Publish();
	}

	bool PrepassRequested() noexcept
	{
#ifdef LAB_CULLING_STANDALONE
		return early.load();
#else
		return early.load() || LabIndirect::WantsPrepass();
#endif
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

	void RunFrame(ID3D11DeviceContext* context, const Frame& frame, ID3D11ShaderResourceView* depth, const DepthInput& input, bool prepass)
	{
		if (!context || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE || cancel)
			return;

		bool initialize = false;
		if (!active) {
			std::scoped_lock lock(mutex);
			if (!request || request->prepass != prepass)
				return;
			// A DevBench request can arrive after this frame's RenderDepth.
			// Do not start a new window halfway through a frame. Once started,
			// every missing witness is still reported. Present bounds the wait.
			if (prepass && !input.viewportCount)
				return;
			active.emplace();
			active->request = std::move(*request);
			request.reset();
			initialize = true;
		}

		auto& capture = *active;
		if (capture.request.prepass != prepass)
			return;
		try {
			ComPtr<ID3D11Device> device;
			context->GetDevice(&device);
			if (initialize) {
				capture.report.id = capture.request.id;
				capture.report.framesRequested = capture.request.frames;
				capture.owner = device;
				Setup(device.Get(), capture);
			}
			if (device.Get() != capture.owner.Get()) {
				cancel = true;
				return;
			}
			uint64_t packetEpoch{};
#ifndef LAB_CULLING_STANDALONE
			if (capture.report.paired) {
				// Do not queue another pass or read back its predecessor before
				// OnPresent has paired the first one with its observed draws.
				for (const auto& s : capture.slots)
					if (s.packetEpoch)
						return;
				if (capture.queued < capture.request.frames) {
					packetEpoch = LabIndirect::PacketAuditEpoch(capture.request.auditId);
					if (!packetEpoch)
						return;
				}
			}
#endif
			reachedPass = true;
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
			if (slot != capture.slots.end()) {
				Queue(device.Get(), context, capture, *slot, frame, depth, input);
				slot->packetEpoch = packetEpoch;
			} else
				++capture.report.missedSamples;
		} catch (const std::exception& e) {
			capture.report.error = e.what();
			Publish();
		}
	}
}
