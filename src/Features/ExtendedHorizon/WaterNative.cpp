#include "WaterNative.h"

#include "Features/ExtendedHorizon.h"
#include "Features/UnifiedWater.h"
#include "Globals.h"
#include "State.h"

#include <atomic>
#include <cstring>

namespace WaterNative
{
	namespace
	{
		constexpr uint32_t MaskTechnique = 0x5C00006D;
		constexpr uint32_t ColorTechnique = 0x5C00018F;
		constexpr uint32_t FlowTechnique = 0x5C00038F;
		std::atomic<WaterPackets::Mode> mode = WaterPackets::Mode::Off;
		std::atomic_bool onlySpecular{};

		struct Thread
		{
			Scope scope{};
			Payload payload{};
			Counters stats{};
			uint64_t serial{};
			bool reserved{};
			bool specular{};
			bool vertex{};
			bool pixel{};
			bool invalid{};
		};
		thread_local Thread thread;
		thread_local bool grid{};

		bool Admitted(const RE::BSGeometry* geometry, bool count = false)
		{
			if (!grid)
				return globals::features::extendedHorizon.OwnsSkirtTile(geometry);
			const auto source = globals::features::unifiedWater.IdentifyGridTile(geometry);
			using Origin = UnifiedWater::TileSource;
			if (count) {
				thread.stats.underRoot += source != Origin::Other;
				thread.stats.sharedBuffers += source == Origin::SharedBuffers;
				thread.stats.sharedMesh += source == Origin::SharedMesh;
			}
			return source == Origin::SharedMesh || source == Origin::SharedBuffers;
		}

		bool Eligible(RE::BSRenderPass* pass, uint32_t technique, bool alpha)
		{
			if (technique != MaskTechnique && technique != ColorTechnique && technique != FlowTechnique)
				return false;
			if (!pass || !pass->geometry || !Admitted(pass->geometry, true))
				return false;
			auto& stats = thread.stats;
			++stats.visits;
			const auto* state = globals::state;
			if (REL::Module::get().version() != SKSE::RUNTIME_SSE_1_5_97 ||
				!state->inWorld || state->IsFullScreenMenuOpen()) {
				++stats.wrongView;
				return false;
			}
			if (alpha) {
				++stats.alpha;
				return false;
			}
			const auto* geometry = pass->geometry;
			const auto& data = geometry->GetGeometryRuntimeData();
			if (!pass->shader || pass->shader->shaderType != RE::BSShader::Type::Water ||
				pass->passEnum != technique) {
				++stats.shaderMismatch;
				++stats.property;
				return false;
			}
			if (pass->numLights || pass->numShadowLights) {
				++stats.lights;
				++stats.property;
				return false;
			}
			if (!pass->shaderProperty || pass->shaderProperty != data.shaderProperty.get() ||
				!pass->shaderProperty->material || pass->shaderProperty->GetRTTI() != globals::rtti::BSWaterShaderPropertyRTTI.get()) {
				++stats.invalidProperty;
				++stats.property;
				return false;
			}
			stats.exampleFlags = geometry->GetFlags02();
			if ((data.alphaProperty && (data.alphaProperty->GetAlphaTesting() || data.alphaProperty->GetAlphaBlending())) ||
				data.skinInstance || (geometry->GetFlags02() & 8) ||
				geometry->GetType() != RE::BSGeometry::Type::kTriShape || !data.rendererData || geometry->GetAppCulled()) {
				if (data.alphaProperty && (data.alphaProperty->GetAlphaTesting() || data.alphaProperty->GetAlphaBlending()))
					++stats.alphaProperty;
				else if (data.skinInstance || (geometry->GetFlags02() & 8))
					++stats.skin;
				else
					++stats.wrongShape;
				++stats.geometry;
				return false;
			}
			const auto& mesh = static_cast<const RE::BSTriShape*>(geometry)->GetTrishapeRuntimeData();
			if (mesh.vertexCount != 4 || mesh.triangleCount != 2) {
				++stats.wrongSize;
				++stats.geometry;
				return false;
			}
			++stats.eligible;
			return true;
		}

		template <class Shader, class ReadValues>
		ID3D11Buffer* ReadBuffer(const Shader* shader, ID3D11Resource* supplied, ReadValues&& readValues)
		{
			if (!shader)
				return nullptr;
			const auto& group = shader->constantBuffers[2];
			auto* buffer = REX::W32::AsReal(group.buffer);
			if (!buffer || buffer != supplied || !group.data) {
				++thread.stats.wrongResource;
				return nullptr;
			}
			D3D11_BUFFER_DESC desc;
			buffer->GetDesc(&desc);
			thread.stats.exampleWidth = desc.ByteWidth;
			if (!(desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER) || desc.Usage != D3D11_USAGE_DYNAMIC || desc.ByteWidth > 512) {
				++thread.stats.wrongStorage;
				return nullptr;
			}
			const auto read = [&](unsigned slot, auto& output) {
				const auto wordOffset = static_cast<uint8_t>(shader->constantTable[slot]);
				const size_t offset = 4 * wordOffset;
				if (wordOffset == 0xff || offset > desc.ByteWidth || sizeof(output) > desc.ByteWidth - offset)
					return false;
				std::memcpy(output.data(), static_cast<const std::byte*>(group.data) + offset, sizeof(output));
				return true;
			};
			if (!readValues(read)) {
				++thread.stats.invalidOffset;
				return nullptr;
			}
			return buffer;
		}
	}

	void Configure(WaterPackets::Mode next, bool specularOnly, bool gridAudit)
	{
		grid = gridAudit && next == WaterPackets::Mode::Observe;
		onlySpecular.store(specularOnly, std::memory_order_relaxed);
		mode.store(next, std::memory_order_release);
	}
	const Counters& Stats() { return thread.stats; }
	void ClearCounters() { thread.stats = {}; }

	NativePass::NativePass(RE::BSRenderPass* pass, uint32_t technique, bool alpha, uint32_t flags)
	{
		if (scopeDepth == 0 && (mode.load(std::memory_order_acquire) == WaterPackets::Mode::Off ||
			(onlySpecular.load(std::memory_order_relaxed) && technique != 0x5C003073)))
			return;
		opened_ = true;
		if (scopeDepth++ != 0) {
			thread.invalid = true;
			return;
		}
		thread.reserved = false;
		thread.specular = technique == 0x5C003073 && pass && pass->passEnum == technique && !alpha && pass->geometry &&
			pass->shader && pass->shader->shaderType == RE::BSShader::Type::Water &&
			Admitted(pass->geometry);
		if (thread.specular) {
			thread.scope = { ++thread.serial, WaterPackets::Phase::Color, pass, pass->passGroupNext,
				technique, flags, globals::state->frameCount };
			return;
		}
		if (!Eligible(pass, technique, alpha))
			return;
		thread.reserved = true;
		thread.invalid = thread.vertex = thread.pixel = false;
		const auto phase = technique == MaskTechnique ? WaterPackets::Phase::Mask : WaterPackets::Phase::Color;
		thread.scope = { ++thread.serial, phase, pass, pass->passGroupNext, technique, flags, globals::state->frameCount };
		thread.payload = {};
	}

	NativePass::~NativePass()
	{
		if (!opened_ || --scopeDepth != 0)
			return;
		if (thread.reserved && (thread.invalid || !thread.vertex ||
			(thread.scope.phase == WaterPackets::Phase::Color && !thread.pixel)))
			++thread.stats.incompleteScopes;
		thread.reserved = false;
	}

	// The wrapper can replace the material while SetupGeometry is in flight.
	// Capture the last write at Unmap. Never reuse mapped memory after this edge.
	void CaptureMaterial(bool pixel, ID3D11Resource* supplied)
	{
		if (!thread.reserved || scopeDepth != 1 || thread.invalid || !supplied)
			return;
		auto& p = thread.payload;
		const auto read = [&](auto* shader, auto& dst, auto& amount, auto& resource) {
			amount = 0;
			resource = nullptr;
			if (!shader)
				return;
			const auto& group = shader->constantBuffers[1];
			auto* buffer = REX::W32::AsReal(group.buffer);
			if (!buffer || buffer != supplied || !group.data)
				return;
			D3D11_BUFFER_DESC desc{};
			buffer->GetDesc(&desc);
			if (!(desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER) || desc.Usage != D3D11_USAGE_DYNAMIC)
				return;
			amount = std::min<UINT>(desc.ByteWidth, static_cast<UINT>(dst.size()));
			std::memcpy(dst.data(), group.data, amount);
			resource = buffer;
		};
		if (pixel) {
			if (globals::game::currentPixelShader)
				read(*globals::game::currentPixelShader, p.pixelMaterial, p.pixelBytes, p.materialPS);
		} else if (globals::game::currentVertexShader) {
			read(*globals::game::currentVertexShader, p.vertexMaterial, p.vertexBytes, p.materialVS);
		}
	}

	bool Compatible(const RE::BSRenderPass* first, const RE::BSRenderPass* next, uint32_t technique)
	{
		if (!first || !next || !next->geometry || !first->geometry || first->shader != next->shader ||
			first->passEnum != technique || next->passEnum != technique ||
			!Admitted(next->geometry))
			return false;
		// The additive water pass carries seven native lights even when
		// its actual CS pixel shader emits constant zero. Only that pass
		// may carry lights. Inspect still has to certify the bound state.
		if (technique == 0x5C003073) {
			if (next->numLights != 7 || first->numLights != 7 ||
				next->numShadowLights != first->numShadowLights)
				return false;
		} else if (next->numLights || next->numShadowLights) {
			return false;
		}
		const auto& a = first->geometry->GetGeometryRuntimeData();
		const auto& b = next->geometry->GetGeometryRuntimeData();
		if (next->geometry->GetAppCulled() || next->geometry->GetType() != RE::BSGeometry::Type::kTriShape ||
			(grid ? (next->geometry->GetFlags02() & 8) != 0 :
				next->geometry->GetFlags02() != first->geometry->GetFlags02()) || b.skinInstance ||
			a.alphaProperty.get() != b.alphaProperty.get() || !b.rendererData || !a.rendererData ||
			a.rendererData->vertexBuffer != b.rendererData->vertexBuffer ||
			a.rendererData->indexBuffer != b.rendererData->indexBuffer ||
			std::memcmp(&a.vertexDesc, &b.vertexDesc, sizeof(a.vertexDesc)) != 0)
			return false;
		const auto& mesh = static_cast<const RE::BSTriShape*>(next->geometry)->GetTrishapeRuntimeData();
		const auto* one = first->shaderProperty;
		const auto* two = next->shaderProperty;
		if (mesh.vertexCount != 4 || mesh.triangleCount != 2 || !one || !two || two != b.shaderProperty.get() ||
			two->GetRTTI() != globals::rtti::BSWaterShaderPropertyRTTI.get() ||
			!one->material || !two->material || one->flags != two->flags)
			return false;
		const auto* left = static_cast<const RE::BSWaterShaderProperty*>(one);
		const auto* right = static_cast<const RE::BSWaterShaderProperty*>(two);
		// Only the flow permutation consumes the cell-specific c13. Its
		// coordinates belong to each property even for shared materials.
		if (technique != MaskTechnique && technique != ColorTechnique && technique != FlowTechnique && technique != 0x5C003073)
			return false;
		// Predict derives all four c13 values for each individual flow tile.
		// The property can still contain coordinates from a preceding frame.
		if (left->waterFlags != right->waterFlags ||
			std::memcmp(&left->plane, &right->plane, sizeof(left->plane)) != 0)
			return false;
		if (one->material == two->material)
			return true;
		// Different clone allocations may hold the same material. Retain the
		// full Water payload, including textures, and exclude refcount and CRC.
		if (one->material->GetType() != RE::BSShaderMaterial::Type::kWater ||
			two->material->GetType() != RE::BSShaderMaterial::Type::kWater)
			return false;
		const auto* x = reinterpret_cast<const std::byte*>(one->material);
		const auto* y = reinterpret_cast<const std::byte*>(two->material);
		return std::memcmp(x, y, sizeof(void*)) == 0 &&
			std::memcmp(x + 0xC, y + 0xC, 0x20) == 0 &&
			std::memcmp(x + 0x30, y + 0x30, sizeof(RE::BSWaterShaderMaterial) - 0x30) == 0;
	}

	void CaptureGeometry(bool pixel, ID3D11Resource* supplied)
	{
		if (!thread.reserved || scopeDepth != 1 || thread.invalid)
			return;
		const auto* state = globals::state;
		auto& result = thread.payload;
		if (pixel) {
			if (thread.scope.phase == WaterPackets::Phase::Mask)
				return;
			// CS binds the replacement shader but retains the native upload table.
			auto* shader = globals::game::currentPixelShader ? *globals::game::currentPixelShader : nullptr;
			if (!thread.pixel && state->customPixelShader && shader) {
				result.psGeometry = ReadBuffer(shader, supplied, [&](auto read) {
					return read(0, result.tile.textureProjection) && read(7, result.reflectionPlane) &&
					       read(9, result.projectionData);
				});
				thread.pixel = result.psGeometry != nullptr;
				if (thread.pixel) {
					++thread.stats.pixelUploads;
					return;
				}
			}
		} else {
			auto* shader = globals::game::currentVertexShader ? *globals::game::currentVertexShader : nullptr;
			if (!thread.vertex && state->customVertexShader && shader) {
				result.vsGeometry = ReadBuffer(shader, supplied, [&](auto read) {
					const bool common = read(0, result.tile.worldViewProjection) && read(1, result.tile.world);
					if (thread.scope.phase == WaterPackets::Phase::Mask)
						return common && read(2, result.tile.previousWorld);
					std::array<float, 3> objectUV{};
					if (!common || !read(4, objectUV))
						return false;
					std::copy(objectUV.begin(), objectUV.end(), result.tile.objectUV.begin());
					if (thread.scope.technique == FlowTechnique && !read(11, result.tile.cellTexCoord))
						return false;
					return true;
				});
				thread.vertex = result.vsGeometry != nullptr;
				if (thread.vertex) {
					++thread.stats.vertexUploads;
					return;
				}
			}
		}
		thread.invalid = true;
		++(pixel ? thread.stats.pixelInvalid : thread.stats.vertexInvalid);
		++thread.stats.badUpload;
	}

	const Scope* Specular()
	{
		return scopeDepth == 1 && thread.specular ? &thread.scope : nullptr;
	}

	const Scope* Current(Payload& output)
	{
		if (!thread.reserved || scopeDepth != 1 || thread.invalid || !thread.vertex ||
			(thread.scope.phase == WaterPackets::Phase::Color && !thread.pixel) ||
		    thread.payload.serial || thread.scope.nativeFrame != globals::state->frameCount)
			return nullptr;
		thread.payload.serial = thread.scope.serial;
		output = thread.payload;
		++thread.stats.completePayloads;
		return &thread.scope;
	}
}
