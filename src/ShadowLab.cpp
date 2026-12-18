#include "ShadowLab.h"
#include "ShadowLabProxy.h"
#include "LabViewLOD.h"
#include "Globals.h"
#include "State.h"

#include <d3d11_1.h>
#include <nlohmann/json.hpp>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ShadowLab
{
	namespace
	{
		using Json = nlohmann::json;
		using Microsoft::WRL::ComPtr;
		constexpr unsigned maxFrames = 8, maxRows = 8192, maxSamples = 8, maxPins = 8192;
		constexpr uint32_t absent = UINT32_MAX;
		enum class Phase : unsigned { Idle, Queued, Drawing, Waiting };

		struct Options
		{
			unsigned frames{ 3 }, samples{ 4 }, ref{};
			uint32_t cascade{ absent };
		};

		struct Readback
		{
			ComPtr<ID3D11Buffer> buffer;
			uint32_t offset{}, count{};
		};

		struct PendingDraw
		{
			size_t row{};
			Readback frame, geometry;
		};

		struct Approval
		{
			ComPtr<ID3D11Buffer> vb, ib, proxy;
			ComPtr<ID3D11DepthStencilView> depth;
			ComPtr<ID3D11VertexShader> vs;
			ComPtr<ID3D11InputLayout> layout;
			ComPtr<ID3D11DepthStencilState> ds;
			ComPtr<ID3D11RasterizerState> raster;
			Json nondescriptor;
			uint32_t viewLevel{};
			float localError{};
			uint32_t id{};
			uint32_t row{ absent };
			std::array<float, 13> objectWorld{};
			std::array<float, 16> descriptor{};
			std::array<float, 16> projection{};
			std::array<float, 16> boundWorld{};
			bool verifyDefault{};
		};

		std::atomic<Phase> phase{ Phase::Idle };
		std::atomic<ID3D11DeviceContext*> hookContext{};
		std::atomic<bool> hookAllKinds{};
		std::atomic<unsigned> applyRequested{}, applyLeft{}, applied{};
		std::atomic<bool> applyBusy{}, stopRequested{};
		std::mutex control;
		Options options;
		uint32_t sequence{};
		std::shared_ptr<const Json> completed;
		Proxy::Rule rule;
		bool requireNif{};
		std::atomic<uint32_t> approvedId{};

		// Immediate-context thread owns the live job and the GPU resources.
		ComPtr<ID3D11DeviceContext> context;
		ComPtr<ID3D11DeviceContext1> context1;
		ComPtr<ID3D11Device> device;
		ComPtr<ID3D11Query> fence;
		Approval approval, candidate;
		Readback candidateVB, candidateIB;
		Json rows, scopes;
		std::vector<PendingDraw> pending;
		std::unordered_map<const void*, uint32_t> identities;
		std::vector<ComPtr<IUnknown>> liveObjects;
		uint32_t frame{}, frameRows{}, frameSamples{}, lost{}, waits{};
		bool fullHooks{}, exhaustedPins{}, failed{};
		thread_local uint32_t currentScope = absent;
		thread_local uint32_t currentCascade = absent;
		thread_local bool collect{};
		thread_local bool canApply{};
		thread_local std::array<float, 16> currentMatrix{};

		template <class T>
		uint32_t Id(T* object)
		{
			if (!object)
				return 0;
			if (auto it = identities.find(object); it != identities.end())
				return it->second;
			if (liveObjects.size() >= maxPins) {
				exhaustedPins = true;
				return 0;
			}
			const auto id = static_cast<uint32_t>(liveObjects.size()) + 1;
			liveObjects.emplace_back(static_cast<IUnknown*>(object));
			identities.emplace(object, id);
			return id;
		}

		Readback QueueRead(ID3D11Buffer* source, uint32_t offset, uint32_t size)
		{
			if (!source || !size)
				return {};
			D3D11_BUFFER_DESC desc{};
			source->GetDesc(&desc);
			if (desc.ByteWidth > 2 * 1024 * 1024 || uint64_t(offset) + size > desc.ByteWidth)
				return {};
			D3D11_BUFFER_DESC staging{};
			staging.ByteWidth = desc.ByteWidth;
			staging.Usage = D3D11_USAGE_STAGING;
			staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			Readback result{};
			if (FAILED(device->CreateBuffer(&staging, nullptr, result.buffer.GetAddressOf())))
				return {};
			context->CopyResource(result.buffer.Get(), source);
			result.offset = offset;
			result.count = size;
			return result;
		}

		std::vector<uint8_t> ReadReady(const Readback& read, bool wait = false)
		{
			D3D11_MAPPED_SUBRESOURCE map{};
			if (!read.buffer || context->Map(read.buffer.Get(), 0, D3D11_MAP_READ, wait ? 0u : static_cast<UINT>(D3D11_MAP_FLAG_DO_NOT_WAIT), &map) != S_OK)
				return {};
			const auto* first = static_cast<const uint8_t*>(map.pData) + read.offset;
			std::vector<uint8_t> value(first, first + read.count);
			context->Unmap(read.buffer.Get(), 0);
			return value;
		}

		Readback ReadConstant(uint32_t slot, uint32_t offset, uint32_t len)
		{
			ComPtr<ID3D11Buffer> buffer;
			UINT first{}, count{};
			if (context1) {
				context1->VSGetConstantBuffers1(slot, 1, buffer.GetAddressOf(), &first, &count);
				if (uint64_t(offset) + len > uint64_t(count) * 16)
					return {};
			} else {
				context->VSGetConstantBuffers(slot, 1, buffer.GetAddressOf());
			}
			return QueueRead(buffer.Get(), first * 16 + offset, len);
		}

		using Matrix = std::array<float, 16>;

		std::optional<Matrix> FrameMirror()
		{
			ComPtr<ID3D11Buffer> actual;
			UINT offset{}, count{};
			if (context1)
				context1->VSGetConstantBuffers1(12, 1, actual.GetAddressOf(), &offset, &count);
			else
				context->VSGetConstantBuffers(12, 1, actual.GetAddressOf());
			auto* engine = globals::game::perFrame.get();
			if (!actual || !engine || actual.Get() != *engine || offset || (context1 && count < 12))
				return std::nullopt;
			const auto& projection = globals::game::frameBufferCached.data.CameraViewProj;
			Matrix output{};
			static_assert(sizeof(projection) == sizeof(output));
			std::memcpy(output.data(), &projection, sizeof(output));
			return output;
		}

		std::optional<Matrix> DecodeMatrix(std::span<const uint8_t> bytes, size_t offset)
		{
			Matrix result{};
			if (bytes.size() < offset + sizeof(result))
				return std::nullopt;
			std::memcpy(result.data(), bytes.data() + offset, sizeof(result));
			if (!std::ranges::all_of(result, [](float v) { return std::isfinite(v); }))
				return std::nullopt;
			return result;
		}

		Matrix Multiply(const Matrix& a, const Matrix& b)
		{
			Matrix result{};
			for (unsigned r = 0; r < 4; ++r)
				for (unsigned c = 0; c < 4; ++c)
					for (unsigned k = 0; k < 4; ++k)
						result[4*r+c] += a[4*r+k] * b[4*k+c];
			return result;
		}

		void ResolveSamples()
		{
			for (const auto& job : pending) {
				const auto frameBytes = ReadReady(job.frame);
				const auto worldBytes = ReadReady(job.geometry);
				const auto vp = DecodeMatrix(frameBytes, 0), world = DecodeMatrix(worldBytes, 0);
				if (!vp || !world)
					continue;
				auto& row = rows[job.row];
				row["constants"] = {
					{ "b12c8", *vp }, { "b2c1", *world },
					{ "exactBytes", { Json(frameBytes), Json(worldBytes) } }
				};
				if (row.value("csUtilityLayout", false))
					row["constants"]["utilityClipFromLocal"] = Multiply(*vp, *world);
			}
		}

		Json Forecast()
		{
			Json decisions = Json::array();
			if (!fullHooks || lost || exhaustedPins || failed)
				return decisions;
			// Only the checked immutable subset can be reused. Unknown and dynamic
			// rows always stay on the original path. No final mixed DSV is a cache source.
			struct Run
			{
				Json key = Json::array(), members = Json::array(), bindings = Json::array();
				unsigned triangles{}, seen{};
			};
			std::unordered_map<uint32_t, Run> previous;
			std::vector<Run> checked(scopes.size());
			for (const auto& row : rows) {
				auto& run = checked[row.at("scope").get<size_t>()];
				++run.seen;
				if (!row.value("immutableCandidate", false) || !row.contains("constants"))
					continue;
				auto member = Json::array({ row["caster"], row["vb"], row["ib"], row["count"],
					row["first"], row["baseVertex"], row["descriptor"] });
				run.members.push_back(member);
				member.push_back(row["binding"]);
				run.bindings.push_back(member);
				member.push_back(row["constants"]["exactBytes"]);
				run.key.push_back(std::move(member));
				run.triangles += row.at("count").get<unsigned>() / 3;
			}
			for (size_t s = 0; s < scopes.size(); ++s) {
				const auto& scope = scopes[s];
				auto& run = checked[s];
				const auto cascade = scope.at("cascade").get<uint32_t>();
				if (run.key.empty()) {
					if (run.seen)
						previous.erase(cascade);
					continue;
				}
				std::sort(run.key.begin(), run.key.end());
				std::sort(run.members.begin(), run.members.end());
				std::sort(run.bindings.begin(), run.bindings.end());
				const auto old = previous.find(cascade);
				const bool reused = old != previous.end() && old->second.key == run.key;
				const char* reason = "no previous witnessed subset";
				if (old != previous.end()) {
					if (reused)
						reason = "exact witnessed subset repeated";
					else if (old->second.members != run.members)
						reason = "caster, pose or geometry changed";
					else if (old->second.bindings != run.bindings)
						reason = "target, viewport or pipeline changed";
					else
						reason = "bound vertex constants changed";
				}
				decisions.push_back({ { "frame", scope["frame"] }, { "scope", s }, { "cascade", cascade },
					{ "checkedDraws", run.key.size() }, { "checkedTriangles", run.triangles },
					{ "reuseSubset", reused }, { "savedTriangles", reused ? run.triangles : 0 },
					{ "reason", reason } });
				previous[cascade] = std::move(run);
			}
			return decisions;
		}

		// Once per requested witness, never on a timed apply. The test NIF
		// metadata can only further restrict a prequalified external rule.
		uint32_t WitnessLevel(const RE::NiAVObject* shape, float& error)
		{
			static const RE::BSFixedString key("CSViewLOD");
			for (unsigned depth = 0; shape && depth < 8; ++depth, shape = shape->parent) {
				const auto* extra = shape->GetExtraData(key);
				if (!extra)
					continue;
				const auto* blob = netimmerse_cast<const RE::NiBinaryExtraData*>(extra);
				if (!blob || !blob->data || !blob->size)
					return 0;
				const auto parsed = LabViewLOD::Parse({ blob->data, blob->size }, rule.leaf, rule.stride, rule.vertexBytes, rule.indexBytes);
				if (!parsed)
					return 0;
				for (uint32_t i = 0; i < parsed->count; ++i) {
					const auto& level = parsed->levels[i];
					if ((level.passes & LabViewLOD::Shadow) && level.indices.size() == 2 * rule.replacement.size() &&
						std::memcmp(level.indices.data(), rule.replacement.data(), level.indices.size()) == 0) {
						error = level.error;
						return i + 1;
					}
				}
				return 0;
			}
			return 0;
		}

		void Publish()
		{
			const auto matchedLevel = candidate.viewLevel;
			const auto sampleRow = candidate.row;
			float pixelScale = 0;
			float pixelError = 0;
			const char* proof = rule.ref ? "no matching eligible draw with available matrix sample" : "no proxy loaded";
			if (!failed) {
				ResolveSamples();
				if (candidate.vb && (!fullHooks || lost || exhaustedPins)) {
					proof = "capture coverage incomplete";
				} else if (candidate.vb) {
					const auto& row = rows[candidate.row];
					if (row.contains("constants") && row["constants"].contains("utilityClipFromLocal")) {
						const auto& vp = candidate.nondescriptor["viewport"][0];
						pixelScale = LabViewLOD::ShadowScale(row["constants"]["utilityClipFromLocal"].get<Matrix>(),
							vp[2].get<float>(), vp[3].get<float>());
						pixelError = pixelScale * candidate.localError;
					}
					if (!row.contains("constants") || row["constants"]["b12c8"] != Json(candidate.projection)) {
						proof = "bound projection and engine mirror were not witnessed equal";
					} else if (requireNif && !matchedLevel) {
						proof = "CSViewLOD missing or incompatible with approved source and shadow indices";
					} else if (!(pixelScale > 0)) {
						proof = "no finite orthographic Utility projection";
					} else if (requireNif && !(pixelError > 0 && pixelError <= 0.75f * 0.8f)) {
						proof = "projected NIF simplification error exceeds the shadow entry budget";
					} else if (!Proxy::MatchesBytes(rule, ReadReady(candidateVB), ReadReady(candidateIB))) {
						proof = "source VB or IB bytes differ or readback was unavailable";
					} else {
						D3D11_BUFFER_DESC desc{};
						desc.ByteWidth = static_cast<UINT>(rule.replacement.size() * sizeof(uint16_t));
						desc.Usage = D3D11_USAGE_IMMUTABLE;
						desc.BindFlags = D3D11_BIND_INDEX_BUFFER;
						const D3D11_SUBRESOURCE_DATA bytes{ rule.replacement.data(), 0, 0 };
						proof = "candidate index buffer creation failed";
						if (SUCCEEDED(device->CreateBuffer(&desc, &bytes, candidate.proxy.GetAddressOf()))) {
							candidate.boundWorld = row["constants"]["b2c1"].get<Matrix>();
							candidate.id = sequence;
							approval = std::move(candidate);
							approvedId.store(sequence);
							proof = approval.verifyDefault ? "exact DEFAULT bytes witnessed; synchronous recheck required" :
							                                 "bound projection and immutable source bytes witnessed";
						}
					}
				}
			}
			auto decisions = Forecast();
			auto output = std::make_shared<const Json>(Json{
				{ "id", sequence }, { "frames", frame }, { "fullHooks", fullHooks }, { "lost", lost },
				{ "pinLimit", exhaustedPins }, { "failed", failed }, { "proxyProof", proof }, { "scopes", std::move(scopes) },
				{ "requireNif", requireNif }, { "viewLevel", matchedLevel },
				{ "proxyReference", rule.ref }, { "proxyRow", sampleRow == absent ? Json(nullptr) : Json(sampleRow) },
				{ "pixelsPerLocal", pixelScale }, { "estimatedPixels", matchedLevel ? Json(pixelError) : Json(nullptr) },
				{ "rows", std::move(rows) }, { "reuse", std::move(decisions) } });
			pending.clear();
			identities.clear();
			liveObjects.clear();
			candidate = {};
			candidateVB = candidateIB = {};
			fence.Reset();
			std::scoped_lock lock(control);
			completed = std::move(output);
			phase.store(Phase::Idle);
		}

		struct State
		{
			ComPtr<ID3D11Buffer> vb, ib;
			ComPtr<ID3D11InputLayout> layout;
			ComPtr<ID3D11VertexShader> vs;
			ComPtr<ID3D11DepthStencilView> depth;
			ComPtr<ID3D11DepthStencilState> ds;
			ComPtr<ID3D11RasterizerState> raster;
			ComPtr<ID3D11Resource> target;
			UINT stride{}, vo{}, io{}, stencil{}, otherTargets{};
			DXGI_FORMAT format{};
			D3D11_PRIMITIVE_TOPOLOGY topology{};
			D3D11_BUFFER_DESC vbDesc{}, ibDesc{};
			D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
			D3D11_TEXTURE2D_DESC targetDesc{};
			D3D11_DEPTH_STENCIL_DESC depthDesc{};
			D3D11_RASTERIZER_DESC rasterDesc{};
			bool extraStages{}, predicate{};
			unsigned mip{}, slice{}, slices{};
			Json viewport = Json::array(), scissor = Json::array();
		};

		State Bindings()
		{
			State s;
			context->IAGetVertexBuffers(0, 1, s.vb.GetAddressOf(), &s.stride, &s.vo);
			context->IAGetIndexBuffer(s.ib.GetAddressOf(), &s.format, &s.io);
			context->IAGetInputLayout(s.layout.GetAddressOf());
			context->IAGetPrimitiveTopology(&s.topology);
			context->VSGetShader(s.vs.GetAddressOf(), nullptr, nullptr);
			context->OMGetDepthStencilState(s.ds.GetAddressOf(), &s.stencil);
			context->RSGetState(s.raster.GetAddressOf());
			ID3D11RenderTargetView* color[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
			context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, color, s.depth.GetAddressOf());
			for (auto* view : color) {
				if (view) {
					++s.otherTargets;
					view->Release();
				}
			}
			if (s.vb)
				s.vb->GetDesc(&s.vbDesc);
			if (s.ib)
				s.ib->GetDesc(&s.ibDesc);
			if (s.ds)
				s.ds->GetDesc(&s.depthDesc);
			if (s.raster)
				s.raster->GetDesc(&s.rasterDesc);
			if (s.depth) {
				s.depth->GetDesc(&s.dsvDesc);
				s.depth->GetResource(s.target.GetAddressOf());
				ComPtr<ID3D11Texture2D> texture;
				if (SUCCEEDED(s.target.As(&texture)))
					texture->GetDesc(&s.targetDesc);
				if (s.dsvDesc.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2D) {
					s.mip = s.dsvDesc.Texture2D.MipSlice;
					s.slices = 1;
				} else if (s.dsvDesc.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DARRAY) {
					s.mip = s.dsvDesc.Texture2DArray.MipSlice;
					s.slice = s.dsvDesc.Texture2DArray.FirstArraySlice;
					s.slices = s.dsvDesc.Texture2DArray.ArraySize;
				}
			}
			ComPtr<ID3D11PixelShader> ps;
			ComPtr<ID3D11GeometryShader> gs;
			ComPtr<ID3D11HullShader> hs;
			ComPtr<ID3D11DomainShader> domain;
			ComPtr<ID3D11Predicate> predicate;
			BOOL predicateValue{};
			context->PSGetShader(ps.GetAddressOf(), nullptr, nullptr);
			context->GSGetShader(gs.GetAddressOf(), nullptr, nullptr);
			context->HSGetShader(hs.GetAddressOf(), nullptr, nullptr);
			context->DSGetShader(domain.GetAddressOf(), nullptr, nullptr);
			context->GetPredication(predicate.GetAddressOf(), &predicateValue);
			s.extraStages = ps || gs || hs || domain;
			s.predicate = bool(predicate);
			std::array<D3D11_VIEWPORT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> ports{};
			UINT n = static_cast<UINT>(ports.size());
			context->RSGetViewports(&n, ports.data());
			for (UINT i = 0; i < n; ++i) {
				const auto& p = ports[i];
				s.viewport.push_back(Json::array({ p.TopLeftX, p.TopLeftY, p.Width, p.Height, p.MinDepth, p.MaxDepth }));
			}
			std::array<D3D11_RECT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> scissors{};
			n = static_cast<UINT>(scissors.size());
			context->RSGetScissorRects(&n, scissors.data());
			for (UINT i = 0; i < n; ++i) {
				const auto& r = scissors[i];
				s.scissor.push_back(Json::array({ r.left, r.top, r.right, r.bottom }));
			}
			return s;
		}

		Json Surface(const State& s)
		{
			return { { "viewFormat", s.dsvDesc.Format }, { "textureFormat", s.targetDesc.Format },
				{ "viewDimension", s.dsvDesc.ViewDimension }, { "viewFlags", s.dsvDesc.Flags },
				{ "width", s.targetDesc.Width }, { "height", s.targetDesc.Height }, { "samples", s.targetDesc.SampleDesc.Count },
				{ "mip", s.mip }, { "slice", s.slice }, { "slices", s.slices }, { "viewport", s.viewport }, { "scissor", s.scissor },
				{ "subresource", s.slices == 1 && s.targetDesc.MipLevels ?
					Json(D3D11CalcSubresource(s.mip, s.slice, s.targetDesc.MipLevels)) : Json(nullptr) } };
		}

		bool SameText(std::string_view a, std::string_view b)
		{
			if (a.size() != b.size())
				return false;
			const auto lower = [](unsigned char ch) { return ch >= 'A' && ch <= 'Z' ? ch + ('a' - 'A') : ch; };
			return std::ranges::equal(a, b, {}, lower, lower);
		}

		bool MatchesRule(const DrawInput& d)
		{
			return d.caster && currentCascade == 1 && d.kind == 0 && !d.first && !d.baseVertex && d.instances == 1 &&
				d.shader == 8 && d.descriptor == 0x2000 && d.count == rule.originalCount &&
				d.caster->ref == rule.ref && d.caster->base == rule.base &&
				SameText(d.caster->model, rule.model) && d.caster->leaf == rule.leaf;
		}

		bool IsOpaqueCandidate(const DrawInput& d, const State& s)
		{
			return d.kind == 0 && d.shader == 8 && d.descriptor == 0x2000 && d.count && d.count % 3 == 0 &&
				d.instances == 1 && d.caster && d.caster->ref && d.caster->formType == 34 && !d.caster->alpha &&
				!d.caster->skinned && !d.caster->model.empty() && !d.caster->leaf.empty() &&
				s.vb && s.ib && s.vb.Get() == d.caster->vertexBuffer && s.ib.Get() == d.caster->indexBuffer &&
				s.layout && s.vs && s.raster && s.ds && s.depth && s.slices == 1 && s.targetDesc.SampleDesc.Count == 1 &&
				!(s.dsvDesc.Flags & D3D11_DSV_READ_ONLY_DEPTH) && s.depthDesc.DepthEnable &&
				s.depthDesc.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL && !s.depthDesc.StencilEnable &&
				(s.depthDesc.DepthFunc == D3D11_COMPARISON_LESS || s.depthDesc.DepthFunc == D3D11_COMPARISON_LESS_EQUAL ||
					s.depthDesc.DepthFunc == D3D11_COMPARISON_GREATER || s.depthDesc.DepthFunc == D3D11_COMPARISON_GREATER_EQUAL) &&
				!s.extraStages && !s.predicate && s.otherTargets == 0 && s.viewport.size() == 1 &&
				s.topology == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
		}

		bool OtherVertexBindings(bool& streamOutput)
		{
			constexpr UINT slots = D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT - 1;
			ID3D11Buffer* extra[slots]{};
			UINT strides[slots]{}, offsets[slots]{};
			context->IAGetVertexBuffers(1, slots, extra, strides, offsets);
			bool bound = false;
			for (auto* buffer : extra) {
				if (buffer) {
					bound = true;
					buffer->Release();
				}
			}
			ID3D11Buffer* streamOut[D3D11_SO_BUFFER_SLOT_COUNT]{};
			context->SOGetTargets(D3D11_SO_BUFFER_SLOT_COUNT, streamOut);
			for (auto* buffer : streamOut) {
				if (buffer) {
					streamOutput = true;
					buffer->Release();
				}
			}
			return bound;
		}
	}

	void HooksInstalled(ID3D11DeviceContext* value, bool allKinds) noexcept
	{
		if (hookContext.load() != value) {
			approvedId.store(0);
			stopRequested.store(true);
		}
		hookAllKinds.store(allKinds);
		hookContext.store(value);
	}

	bool Busy() noexcept
	{
		return phase.load() != Phase::Idle || applyBusy.load();
	}

	bool ObserveDraw(ID3D11DeviceContext* drawContext, const DrawInput& d, IndexedCall indexed)
	{
		if (!Observing() || drawContext != context.Get())
			return false;
		const bool record = collect && currentScope != absent;
		const bool proxyMatch = (canApply || record) && rule.ref && MatchesRule(d);
		if (!record && (!proxyMatch || !indexed))
			return false;
		if (record && frameRows++ >= maxRows) {
			++lost;
			return false;
		}
		const auto state = Bindings();
		const auto surface = Surface(state);
		const auto* renderState = globals::state;
		const auto* customVS = renderState ? renderState->customVertexShader : nullptr;
		const auto vsDescriptor = renderState ? renderState->modifiedVertexDescriptor : 0u;
		const bool boundCustom = customVS && state.vs && reinterpret_cast<const void*>(customVS->shader) == state.vs.Get();
		// Native pass descriptor and CS Utility VS flags are separate namespaces.
		const bool csUtilityLayout = d.shader == 8 && d.descriptor == 0x2000 && boundCustom &&
			(vsDescriptor == 0x2000 || vsDescriptor == 0x4000 || vsDescriptor == 0xc000);
		const bool opaque = IsOpaqueCandidate(d, state);
		bool streamOutput = false;
		const bool extraVB = (proxyMatch || (csUtilityLayout && opaque)) && OtherVertexBindings(streamOutput);
		const bool eligible = csUtilityLayout && opaque && !streamOutput && !extraVB;
		const bool immutable = eligible && state.vbDesc.Usage == D3D11_USAGE_IMMUTABLE && state.ibDesc.Usage == D3D11_USAGE_IMMUTABLE;
		// A DEFAULT resource can change under the same identity. Never forecast
		// cache hits for it. Restrict this diagnostic to one named NIF and C1.
		const auto plainDefault = [](const D3D11_BUFFER_DESC& b, UINT bind) {
			return b.Usage == D3D11_USAGE_DEFAULT && b.BindFlags == bind && !b.CPUAccessFlags && !b.MiscFlags;
		};
		// ShaderCache's reflected vertexDesc starts at 0xf and adds three
		// fields per semantic. Utility 0xc000 uses POSITION0 only. A stale
		// vertex stream in a higher IA slot cannot supply another VS input.
		constexpr uint64_t positionMask = 0xffull | (1ull << 44) | (1ull << 54);
		const bool positionOnly = csUtilityLayout && vsDescriptor == 0xc000 &&
			customVS->id == vsDescriptor && customVS->vertexDesc == positionMask;
		const bool verifyDefault = proxyMatch && requireNif && opaque && !streamOutput && positionOnly &&
			plainDefault(state.vbDesc, D3D11_BIND_VERTEX_BUFFER) && plainDefault(state.ibDesc, D3D11_BIND_INDEX_BUFFER);
		if (proxyMatch && (immutable || verifyDefault) && !state.vo && !state.io && state.stride == rule.stride &&
			state.format == DXGI_FORMAT_R16_UINT && state.vbDesc.ByteWidth == rule.vertexBytes.size() &&
			state.ibDesc.ByteWidth == rule.indexBytes.size()) {
			const auto mirror = FrameMirror();
			if (record && mirror && !candidate.vb && d.caster->hasWorld && frameSamples < options.samples &&
				(!options.ref || d.caster->ref == options.ref)) {
				candidate.viewLevel = requireNif ? WitnessLevel(d.caster->geometry, candidate.localError) : 0;
				candidate.vb = state.vb;
				candidate.ib = state.ib;
				candidate.depth = state.depth;
				candidate.vs = state.vs;
				candidate.layout = state.layout;
				candidate.ds = state.ds;
				candidate.raster = state.raster;
				candidate.nondescriptor = surface;
				candidate.row = static_cast<uint32_t>(rows.size());
				candidate.objectWorld = d.caster->world;
				candidate.descriptor = currentMatrix;
				candidate.projection = *mirror;
				candidate.verifyDefault = verifyDefault;
				candidateVB = QueueRead(state.vb.Get(), 0, state.vbDesc.ByteWidth);
				candidateIB = QueueRead(state.ib.Get(), 0, state.ibDesc.ByteWidth);
			}
			if (canApply && !stopRequested.load() && approvedId.load() && indexed && approval.proxy && approval.vb.Get() == state.vb.Get() &&
				approval.ib.Get() == state.ib.Get() && approval.depth.Get() == state.depth.Get() &&
				approval.vs.Get() == state.vs.Get() && approval.layout.Get() == state.layout.Get() &&
				approval.ds.Get() == state.ds.Get() && approval.raster.Get() == state.raster.Get() &&
				approval.nondescriptor == surface && d.caster->hasWorld && mirror && *mirror == approval.projection &&
				approval.objectWorld == d.caster->world && approval.descriptor == currentMatrix && approval.verifyDefault == verifyDefault) {
				if (verifyDefault) {
					if (applied.load() >= 8)
						return false;
					const auto vb = QueueRead(state.vb.Get(), 0, state.vbDesc.ByteWidth);
					const auto ib = QueueRead(state.ib.Get(), 0, state.ibDesc.ByteWidth);
					const auto frameCB = ReadConstant(12, 8 * 16, sizeof(Matrix));
					const auto objectCB = ReadConstant(2, 16, sizeof(Matrix));
					if (!Proxy::MatchesBytes(rule, ReadReady(vb, true), ReadReady(ib, true)) ||
						DecodeMatrix(ReadReady(frameCB, true), 0) != approval.projection ||
						DecodeMatrix(ReadReady(objectCB, true), 0) != approval.boundWorld)
						return false;
				}
				context->IASetIndexBuffer(approval.proxy.Get(), DXGI_FORMAT_R16_UINT, 0);
				indexed(drawContext, static_cast<uint32_t>(rule.replacement.size()), 0, 0);
				context->IASetIndexBuffer(state.ib.Get(), state.format, state.io);
				++applied;
				return true;
			}
		}
		if (!record)
			return false;
		Json row{
			{ "scope", currentScope }, { "kind", d.kind }, { "count", d.count }, { "first", d.first },
			{ "baseVertex", d.baseVertex }, { "instances", d.instances }, { "shader", d.shader },
			{ "descriptor", d.descriptor }, { "vb", Id(state.vb.Get()) }, { "ib", Id(state.ib.Get()) },
			{ "vertexDescriptor", vsDescriptor }, { "csUtilityLayout", csUtilityLayout }, { "immutableCandidate", immutable },
			{ "verifiedDefaultRequired", verifyDefault },
			{ "binding", { { "surface", surface }, { "dsv", Id(state.depth.Get()) },
				{ "resource", Id(state.target.Get()) }, { "vs", Id(state.vs.Get()) }, { "layout", Id(state.layout.Get()) },
				{ "ds", Id(state.ds.Get()) }, { "raster", Id(state.raster.Get()) },
				{ "stride", state.stride }, { "vo", state.vo }, { "io", state.io }, { "format", state.format },
				{ "topology", state.topology }, { "depthFunc", state.depthDesc.DepthFunc },
				{ "vbUsage", state.vbDesc.Usage }, { "ibUsage", state.ibDesc.Usage },
				{ "colorTargets", state.otherTargets }, { "extraStages", state.extraStages }, { "predicated", state.predicate },
				{ "fill", state.rasterDesc.FillMode }, { "cull", state.rasterDesc.CullMode },
				{ "isCCW", bool(state.rasterDesc.FrontCounterClockwise) },
				{ "scissorEnabled", bool(state.rasterDesc.ScissorEnable) }, { "depthClip", bool(state.rasterDesc.DepthClipEnable) },
				{ "bias", { state.rasterDesc.DepthBias, state.rasterDesc.DepthBiasClamp, state.rasterDesc.SlopeScaledDepthBias } } } }
		};
		if (d.caster && state.vb && state.ib && state.vb.Get() == d.caster->vertexBuffer && state.ib.Get() == d.caster->indexBuffer)
			row["caster"] = { { "ref", d.caster->ref }, { "base", d.caster->base }, { "type", d.caster->formType },
				{ "model", d.caster->model }, { "leaf", d.caster->leaf }, { "skin", d.caster->skinned }, { "alpha", d.caster->alpha } };
		if (proxyMatch) {
			float localError{};
			row["probe"] = { { "boundCustom", boundCustom }, { "opaque", opaque }, { "extraVB", extraVB },
				{ "positionOnly", positionOnly }, { "streamOutput", streamOutput },
				{ "customID", customVS ? customVS->id : 0 }, { "attributes", customVS ? customVS->vertexDesc : 0 },
				{ "mirror", FrameMirror().has_value() }, { "vbBytes", state.vbDesc.ByteWidth }, { "ibBytes", state.ibDesc.ByteWidth },
				{ "vbBind", state.vbDesc.BindFlags }, { "ibBind", state.ibDesc.BindFlags },
				{ "nifLevel", requireNif ? WitnessLevel(d.caster->geometry, localError) : 0 } };
		}
		if (row.contains("caster") && d.caster->hasWorld)
			row["caster"]["world"] = d.caster->world;
		if (d.shader == 8 && d.descriptor == 0x2000 && d.kind == 0 &&
			(!options.ref || (row.contains("caster") && d.caster->ref == options.ref)) && frameSamples < options.samples) {
			++frameSamples;
			pending.push_back({ rows.size(), ReadConstant(12, 8 * 16, 16 * sizeof(float)),
				ReadConstant(2, 16, 16 * sizeof(float)) });
		}
		rows.push_back(std::move(row));
		return false;
	}

	Json Control(const Json& args)
	{
		const auto action = args.value("action", "status");
		std::scoped_lock lock(control);
		const auto busy = phase.load() != Phase::Idle;
		const bool applying = applyBusy.load();
		if (action == "capture") {
			if (!hookContext.load())
				return { { "error", "DrawSurvey hooks are unavailable on the game context" } };
			if (busy || applying)
				return { { "error", "shadow job already active" } };
			Options settings{
				args.value("frames", 3u), args.value("matrixSamples", 4u),
				args.value("reference", 0u), args.value("cascade", absent)
			};
			if (!settings.frames || settings.frames > maxFrames || settings.samples > maxSamples ||
				(settings.cascade != absent && settings.cascade > 3))
				return { { "error", "expected 1..8 frames, 0..8 matrixSamples per frame, and optional cascade 0..3" } };
			options = settings;
			approvedId.store(0);
			++sequence;
			phase.store(Phase::Queued);
			return { { "queued", true }, { "id", sequence } };
		}
		if (action == "load-proxy") {
			if (busy || applying || !hookContext.load())
				return { { "error", "proxy load requires idle installed hooks" } };
			Proxy::Rule loaded;
			std::string error;
			if (!Proxy::Load(args.value("file", ""), loaded, error))
				return { { "error", error } };
			requireNif = args.value("requireNif", false);
			approvedId.store(0);
			rule = std::move(loaded);
			return { { "loaded", true }, { "reference", rule.ref }, { "cascade", 1 }, { "requireNif", requireNif } };
		}
		if (action == "apply-proxy") {
			const auto id = args.value("id", 0u);
			const auto frames = args.value("frames", 0u);
			if (busy || applying || !hookContext.load() || !id || id != approvedId.load() ||
				!frames || frames > 120 || !args.value("verifiedProjection", false))
				return { { "error", "apply requires approved capture id, explicit verifiedProjection, and 1..120 idle frames" } };
			applied.store(0);
			stopRequested.store(false);
			applyBusy.store(true);
			applyRequested.store(frames);
			return { { "queued", true }, { "id", id }, { "frames", frames } };
		}
		if (action == "stop-proxy") {
			stopRequested.store(true);
			return { { "stopping", applying } };
		}
		if (action != "status")
			return { { "error", "unknown shadow lab action" } };
		Json response{ { "busy", busy }, { "ready", completed != nullptr }, { "approvedId", approvedId.load() },
			{ "applying", applying }, { "remaining", std::max(applyLeft.load(), applyRequested.load()) },
			{ "substituted", applied.load() } };
		if (!completed || busy)
			return response;
		const auto& data = *completed;
		if (args.contains("id") && args["id"] != data["id"])
			return { { "error", "capture id mismatch" } };
		for (auto key : { "id", "frames", "fullHooks", "lost", "pinLimit", "failed", "proxyProof", "requireNif", "viewLevel",
			     "proxyReference", "proxyRow", "pixelsPerLocal", "estimatedPixels", "scopes", "reuse" })
			response[key] = data[key];
		const auto& result = data["rows"];
		const auto start = std::min<size_t>(args.value("offset", 0u), result.size());
		const auto end = std::min(start + std::clamp<size_t>(args.value("limit", 64u), 1, 128), result.size());
		response["rows"] = Json::array();
		for (auto i = start; i < end; ++i)
			response["rows"].push_back(result[i]);
		response["offset"] = start;
		response["nextOffset"] = end < result.size() ? Json(end) : Json(nullptr);
		response["totalRows"] = result.size();
		return response;
	}

	bool Active() noexcept { return collect || canApply; }
	bool Observing() noexcept { return Active() && currentCascade != absent; }

	void BeginFrame(ID3D11DeviceContext* value)
	{
		const auto state = phase.load();
		if (state == Phase::Idle && !applyBusy.load())
			return;
		if (applyBusy.load() && stopRequested.load()) {
			applyRequested.store(0);
			applyLeft.store(0);
			applyBusy.store(false);
		}
		if (!value || value != hookContext.load() || (context && state != Phase::Queued && value != context.Get())) {
			applyLeft.store(0);
			applyRequested.store(0);
			approvedId.store(0);
			approval = {};
			applyBusy.store(false);
			if (state != Phase::Idle) {
				failed = true;
				Publish();
			}
			return;
		}
		if (auto count = applyRequested.exchange(0))
			applyLeft.store(count);
		canApply = applyLeft.load() && approvedId.load() && approval.proxy;
		if (applyLeft.load() && !canApply) {
			applyLeft.store(0);
			applyBusy.store(false);
		}
		if (state == Phase::Queued) {
			approval = {};
			context = value;
			context.As(&context1);
			context->GetDevice(device.ReleaseAndGetAddressOf());
			frame = lost = waits = 0;
			exhaustedPins = failed = false;
			rows = scopes = Json::array();
			fullHooks = hookAllKinds.load();
			const D3D11_QUERY_DESC desc{ D3D11_QUERY_EVENT, 0 };
			if (FAILED(device->CreateQuery(&desc, fence.GetAddressOf()))) {
				failed = true;
				Publish();
				return;
			}
			phase.store(Phase::Drawing);
		}
		if (phase.load() == Phase::Drawing) {
			++frame;
			frameRows = frameSamples = 0;
			collect = true;
		} else if (state == Phase::Waiting) {
			BOOL ready{};
			const auto result = context->GetData(fence.Get(), &ready, sizeof(ready), D3D11_ASYNC_GETDATA_DONOTFLUSH);
			if (result == S_OK && ready)
				Publish();
			else if (FAILED(result) || ++waits >= 120) {
				failed = true;
				Publish();
			}
		}
	}

	void EndFrame()
	{
		if (canApply) {
			canApply = false;
			auto count = applyLeft.load();
			while (count && !applyLeft.compare_exchange_weak(count, count - 1)) {}
			if (count <= 1 || stopRequested.load()) {
				applyLeft.store(0);
				applyBusy.store(false);
			}
		}
		if (!collect)
			return;
		collect = false;
		if (frame == options.frames) {
			context->End(fence.Get());
			phase.store(Phase::Waiting);
		}
	}

	Scope::Scope(uint32_t cascade, const void* transform) : previous(currentCascade), index(currentScope)
	{
		if (!Active())
			return;
		active = true;
		currentCascade = cascade;
		currentScope = absent;
		previousMatrix = currentMatrix;
		currentMatrix = {};
		if (transform)
			std::memcpy(currentMatrix.data(), transform, sizeof(currentMatrix));
		if (!collect || (options.cascade != absent && options.cascade != cascade))
			return;
		if (scopes.size() >= maxFrames * 32) {
			++lost;
			return;
		}
		currentScope = static_cast<uint32_t>(scopes.size());
		source = transform;
		scopes.push_back({ { "frame", frame }, { "cascade", cascade }, { "before", currentMatrix } });
	}

	Scope::~Scope()
	{
		if (!active)
			return;
		if (source && currentScope != absent) {
			Matrix matrix{};
			std::memcpy(matrix.data(), source, sizeof(matrix));
			scopes[currentScope]["after"] = matrix;
		}
		currentScope = index;
		currentCascade = previous;
		currentMatrix = previousMatrix;
	}
}
