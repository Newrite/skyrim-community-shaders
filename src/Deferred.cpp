#include "Deferred.h"
#include "FramePipeline/PassTiming.h"
#include "LabCulling.h"
#include "LabDepth.h"
#include "LabDepthSource.h"
#include "LabGpuReplay.h"
#include "LabIndirect.h"
#include "Features/ViewAtmosphere.h"

#include <DDSTextureLoader.h>
#include <array>
#include <cmath>
#include <cstring>
#include <utility>

#include "ShaderCache.h"
#include "State.h"
#include "Utils/D3D.h"
#include "VanillaBinding.h"

#include "Features/CSEditor.h"
#include "Features/DynamicCubemaps.h"
#include "Features/Effects11.h"
#include "Features/ExponentialHeightFog.h"
#include "Features/IBL.h"
#include "Features/PhysicalSky.h"
#include "Features/ScreenSpaceGI.h"
#include "Features/Skylighting.h"
#include "Features/SubsurfaceScattering.h"
#include "Features/TerrainBlending.h"
#include "Features/Upscaling.h"

#include "Hooks.h"

struct DepthStates
{
	ID3D11DepthStencilState* a[6][40];
};

struct BlendStates
{
	ID3D11BlendState* a[7][2][13][2];

	static BlendStates* GetSingleton()
	{
		static auto blendStates = reinterpret_cast<BlendStates*>(REL::RelocationID(524749, 411364).address());
		return blendStates;
	}
};

void SetupRenderTarget(RE::RENDER_TARGET target, D3D11_TEXTURE2D_DESC texDesc, D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc, D3D11_RENDER_TARGET_VIEW_DESC rtvDesc, D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc, DXGI_FORMAT format, uint bindFlags, const char* name)
{
	auto renderer = globals::game::renderer;
	auto device = globals::d3d::device;

	texDesc.BindFlags = bindFlags;
	texDesc.Format = format;
	srvDesc.Format = format;
	rtvDesc.Format = format;
	uavDesc.Format = format;

	auto& data = renderer->GetRuntimeData().renderTargets[target];

	if (data.UAV) {
		data.UAV->Release();
		data.UAV = nullptr;
	}
	if (data.RTV) {
		data.RTV->Release();
		data.RTV = nullptr;
	}
	if (data.SRVCopy) {
		data.SRVCopy->Release();
		data.SRVCopy = nullptr;
	}
	if (data.SRV) {
		data.SRV->Release();
		data.SRV = nullptr;
	}
	if (data.textureCopy) {
		data.textureCopy->Release();
		data.textureCopy = nullptr;
	}
	if (data.texture) {
		data.texture->Release();
		data.texture = nullptr;
	}

	DX::ThrowIfFailed(device->CreateTexture2D(&texDesc, nullptr, REX::W32::AsReal(&data.texture)));

	if (texDesc.BindFlags & D3D11_BIND_SHADER_RESOURCE)
		DX::ThrowIfFailed(device->CreateShaderResourceView(REX::W32::AsReal(data.texture), &srvDesc, REX::W32::AsReal(&data.SRV)));

	if (texDesc.BindFlags & D3D11_BIND_RENDER_TARGET)
		DX::ThrowIfFailed(device->CreateRenderTargetView(REX::W32::AsReal(data.texture), &rtvDesc, REX::W32::AsReal(&data.RTV)));

	if (texDesc.BindFlags & D3D11_BIND_UNORDERED_ACCESS)
		DX::ThrowIfFailed(device->CreateUnorderedAccessView(REX::W32::AsReal(data.texture), &uavDesc, REX::W32::AsReal(&data.UAV)));

	Util::SetResourceName(REX::W32::AsReal(data.texture), "%s", name);
	Util::SetResourceName(REX::W32::AsReal(data.SRV), "%s SRV", name);
	Util::SetResourceName(REX::W32::AsReal(data.RTV), "%s RTV", name);
	Util::SetResourceName(REX::W32::AsReal(data.UAV), "%s UAV", name);
}

void Deferred::SetupResources()
{
	auto renderer = globals::game::renderer;

	{
		auto& main = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];

		D3D11_TEXTURE2D_DESC texDesc{};
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
		D3D11_RENDER_TARGET_VIEW_DESC rtvDesc = {};
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};

		REX::W32::AsReal(main.texture)->GetDesc(&texDesc);
		REX::W32::AsReal(main.SRV)->GetDesc(&srvDesc);
		REX::W32::AsReal(main.RTV)->GetDesc(&rtvDesc);
		REX::W32::AsReal(main.UAV)->GetDesc(&uavDesc);

		// Available targets:
		// MAIN ONLY ALPHA
		// WATER REFLECTIONS
		// BLURFULL_BUFFER
		// LENSFLAREVIS
		// SAO DOWNSCALED
		// SAO CAMERAZ+MIP_LEVEL_0_ESRAM
		// SAO_RAWAO_DOWNSCALED
		// SAO_RAWAO_PREVIOUS_DOWNSCALDE
		// SAO_TEMP_BLUR_DOWNSCALED
		// INDIRECT
		// INDIRECT_DOWNSCALED
		// RAWINDIRECT
		// RAWINDIRECT_DOWNSCALED
		// RAWINDIRECT_PREVIOUS
		// RAWINDIRECT_PREVIOUS_DOWNSCALED
		// RAWINDIRECT_SWAP
		// VOLUMETRIC_LIGHTING_HALF_RES
		// VOLUMETRIC_LIGHTING_BLUR_HALF_RES
		// VOLUMETRIC_LIGHTING_QUARTER_RES
		// VOLUMETRIC_LIGHTING_BLUR_QUARTER_RES
		// TEMPORAL_AA_WATER_1
		// TEMPORAL_AA_WATER_2

		// Albedo
		SetupRenderTarget(ALBEDO, texDesc, srvDesc, rtvDesc, uavDesc, DXGI_FORMAT_R10G10B10A2_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, "Deferred::Albedo");
		// Specular
		SetupRenderTarget(SPECULAR, texDesc, srvDesc, rtvDesc, uavDesc, DXGI_FORMAT_R11G11B10_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, "Deferred::Specular");
		// Reflectance
		SetupRenderTarget(REFLECTANCE, texDesc, srvDesc, rtvDesc, uavDesc, DXGI_FORMAT_R11G11B10_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, "Deferred::Reflectance");
		// Normal + Roughness
		SetupRenderTarget(NORMALROUGHNESS, texDesc, srvDesc, rtvDesc, uavDesc, DXGI_FORMAT_R10G10B10A2_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, "Deferred::NormalRoughness");
		// Masks
		SetupRenderTarget(MASKS, texDesc, srvDesc, rtvDesc, uavDesc, DXGI_FORMAT_R11G11B10_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, "Deferred::Masks");
		// Masks2 (vertexAO; fp16 to allow blending)
		SetupRenderTarget(MASKS2, texDesc, srvDesc, rtvDesc, uavDesc, DXGI_FORMAT_R16_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, "Deferred::Masks2");

		// TAA water history buffers need RGBA16: alpha stores premultiplied coverage for ISWaterBlend
		SetupRenderTarget(RE::RENDER_TARGETS::kWATER_1, texDesc, srvDesc, rtvDesc, uavDesc, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, "Deferred::Water1");
		SetupRenderTarget(RE::RENDER_TARGETS::kWATER_2, texDesc, srvDesc, rtvDesc, uavDesc, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, "Deferred::Water2");
	}

	{
		auto device = globals::d3d::device;

		D3D11_SAMPLER_DESC samplerDesc = {};
		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.MaxAnisotropy = 1;
		samplerDesc.MinLOD = 0;
		samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, &linearSampler));
		Util::SetResourceName(linearSampler, "Deferred::LinearSampler");

		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, &pointSampler));
		Util::SetResourceName(pointSampler, "Deferred::PointSampler");
	}

	// Directional shadow structured buffer (t98): CPU-written each frame, read-only on GPU.
	// One element holds the sun cascade data uploaded from BSShadowDirectionalLight.
	{
		D3D11_BUFFER_DESC sbDesc{};
		sbDesc.Usage = D3D11_USAGE_DYNAMIC;
		sbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		sbDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		sbDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		sbDesc.StructureByteStride = sizeof(DirectionalShadowLightData);
		sbDesc.ByteWidth = sizeof(DirectionalShadowLightData);

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = DXGI_FORMAT_UNKNOWN;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srvDesc.Buffer.FirstElement = 0;
		srvDesc.Buffer.NumElements = 1;

		delete directionalShadowLights;
		directionalShadowLights = new Buffer(sbDesc, nullptr, "Deferred::DirectionalShadowLights");
		directionalShadowLights->CreateSRV(srvDesc);
	}
}

void Deferred::ReflectionsPrepasses()
{
	ZoneScoped;
	TracyD3D11Zone(globals::state->tracyCtx, "Reflections Prepass");

	auto shaderCache = globals::shaderCache;

	if (!shaderCache->IsEnabled())
		return;

	auto state = globals::state;

	state->activeReflections = true;
	globals::features::viewAtmosphere.Unbind();
	state->UpdateSharedData(false, false);

	auto context = globals::d3d::context;
	context->OMSetRenderTargets(0, nullptr, nullptr);  // Unbind all bound render targets

	globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);  // Run OMSetRenderTargets again

	Feature::ForEachLoadedFeature("ReflectionsPrepass", [](Feature* feature) { feature->ReflectionsPrepass(); }, true);
	globals::features::viewAtmosphere.RenderReflection();
}

void Deferred::EarlyPrepasses()
{
	ZoneScoped;
	TracyD3D11Zone(globals::state->tracyCtx, "Early Prepass");

	sceneDepthFinal = false;

	auto shaderCache = globals::shaderCache;

	if (!shaderCache->IsEnabled())
		return;

	globals::state->UpdateSharedData(false, true);

	auto context = globals::d3d::context;
	context->OMSetRenderTargets(0, nullptr, nullptr);  // Unbind all bound render targets

	globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);  // Run OMSetRenderTargets again

	// Shadow maps have just been rendered — upload BSShadowDirectionalLight data to t98.
	CopyShadowLightData();

	Feature::ForEachLoadedFeature("EarlyPrepass", [](Feature* feature) { feature->EarlyPrepass(); }, true);
}

void Deferred::PrepassPasses()
{
	ZoneScoped;
	TracyD3D11Zone(globals::state->tracyCtx, "Prepass");

	auto shaderCache = globals::shaderCache;

	if (!shaderCache->IsEnabled())
		return;

	auto context = globals::d3d::context;
	context->OMSetRenderTargets(0, nullptr, nullptr);  // Unbind all bound render targets

	globals::features::viewAtmosphere.Prepare();
	Feature::ForEachLoadedFeature("Prepass", [](Feature* feature) { feature->Prepass(); }, true);
	Feature::ForEachLoadedFeature("PostPrepass", [](Feature* feature) { feature->PostPrepass(); }, true);
	globals::features::viewAtmosphere.Render();
}

void Deferred::StartDeferred()
{
	sceneDepthFinal = false;
	if (!globals::state->inWorld)
		return;
	globals::state->UpdateSharedData(true, false);

	auto shadowState = globals::game::shadowState;
	auto& renderTargets = shadowState->GetRuntimeData().renderTargets;
	auto& setRenderTargetMode = shadowState->GetRuntimeData().setRenderTargetMode;
	auto& stateUpdateFlags = shadowState->GetRuntimeData().stateUpdateFlags;

	// Backup original render targets
	for (uint i = 0; i < 4; i++) {
		forwardRenderTargets[i] = renderTargets[i];
	}

	RE::RENDER_TARGET targets[8]{
		RE::RENDER_TARGET::kMAIN,
		RE::RENDER_TARGET::kMOTION_VECTOR,
		NORMALROUGHNESS,
		ALBEDO,
		SPECULAR,
		REFLECTANCE,
		MASKS,
		MASKS2
	};

	for (uint i = 2; i < 8; i++) {
		renderTargets[i] = targets[i];                                             // We must use unused targets to be indexable
		setRenderTargetMode[i] = RE::BSGraphics::SetRenderTargetMode::SRTM_CLEAR;  // Dirty from last frame, this calls ClearRenderTargetView once
	}

	stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);  // Run OMSetRenderTargets again

	deferredPass = true;

	{
		auto context = globals::d3d::context;

		ID3D11Buffer* buffers[1] = { *globals::game::perFrame.get() };
		context->CSSetConstantBuffers(12, 1, buffers);
	}

	PrepassPasses();

	OverrideBlendStates();
}

namespace
{
	struct PrepassWitness
	{
		LabDepth::PrepassSource source;
		std::array<float, 19> camera{};
		std::optional<D3D11_VIEWPORT> viewport;
		const char* status = "missing RenderDepth publication";
		bool published{};
	};

	PrepassWitness witness;
	// The first opaque batch and the later ordinary groups precede deferred
	// terrain and blended decals. All are inside the existing outer timer.
	thread_local std::optional<LabIndirect::OpaqueScope> labOpaque;
	thread_local Profiler::DiagnosticToken gbufferTiming, gbufferTailTiming;
	thread_local bool gbufferSplit{};
	constexpr std::uintptr_t kFirstOpaqueReturn = 0x12CAD63;
	constexpr std::uintptr_t kBlendedDecalsReturn = 0x12CAFEE;

	enum class OpaqueCaller { Unknown, Native, Underwater, UnderwaterRejected };

	template <class T>
	bool ReadOpaqueWitness(std::uintptr_t address, T& value) noexcept
	{
		SIZE_T bytes{};
		return address && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address),
			&value, sizeof(value), &bytes) && bytes == sizeof(value);
	}

	std::uintptr_t FollowOpaqueRelative(std::uintptr_t address, std::size_t length, std::int32_t relative) noexcept
	{
		return static_cast<std::uintptr_t>(static_cast<std::intptr_t>(address + length) + relative);
	}

	bool OpaqueRedirectsTo(std::uintptr_t address, std::uintptr_t expected) noexcept
	{
		// Native rel32 calls may target one or two nearby dispatch islands.
		for (unsigned hop = 0; hop < 3 && address; ++hop) {
			if (address == expected)
				return true;
			std::array<std::uint8_t, 6> branch{};
			if (!ReadOpaqueWitness(address, branch))
				return false;
			std::int32_t displacement{};
			if (branch[0] == 0xE9) {
				std::memcpy(&displacement, branch.data() + 1, sizeof(displacement));
				address = FollowOpaqueRelative(address, 5, displacement);
			} else if (branch[0] == 0xFF && branch[1] == 0x25) {
				std::memcpy(&displacement, branch.data() + 2, sizeof(displacement));
				if (!ReadOpaqueWitness(FollowOpaqueRelative(address, 6, displacement), address))
					return false;
			} else {
				return false;
			}
		}
		return address == expected;
	}


	enum class OpaqueEndCaller { Unknown, Native, CausticLight, Rejected };

	OpaqueEndCaller VerifyOpaqueEndCaller(std::uintptr_t caller, std::uintptr_t expectedThunk) noexcept
	{
		const auto image = REL::Module::get().base();
		const auto nativeReturn = image + kBlendedDecalsReturn;
		const auto module = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(L"CausticLight.dll"));
		const bool native = caller == nativeReturn;
		if (!native && (!module || caller != module + 0x6038A))
			return OpaqueEndCaller::Unknown;

		const auto nativeCall = nativeReturn - 5;
		std::array<std::uint8_t, 5> call{};
		if (!ReadOpaqueWitness(nativeCall, call) || call[0] != 0xE8)
			return OpaqueEndCaller::Rejected;
		std::int32_t displacement{};
		std::memcpy(&displacement, call.data() + 1, sizeof(displacement));
		const auto nativeTarget = FollowOpaqueRelative(nativeCall, call.size(), displacement);
		if (native)
			return OpaqueRedirectsTo(nativeTarget, expectedThunk) ? OpaqueEndCaller::Native : OpaqueEndCaller::Rejected;

		IMAGE_DOS_HEADER dos{};
		IMAGE_NT_HEADERS64 nt{};
		if (!ReadOpaqueWitness(module, dos) || dos.e_magic != IMAGE_DOS_SIGNATURE ||
		    dos.e_lfanew < 0 || dos.e_lfanew > 0x1000 ||
		    !ReadOpaqueWitness(module + static_cast<std::uintptr_t>(dos.e_lfanew), nt) ||
		    nt.Signature != IMAGE_NT_SIGNATURE || nt.FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
		    nt.FileHeader.TimeDateStamp != 0x6ACE575C || nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
		    nt.OptionalHeader.SizeOfImage != 0x11A000)
			return OpaqueEndCaller::Rejected;

		// The active provider calls the saved target, then tail-jumps to its own work.
		// A matching return PC is insufficient if either live dispatch edge changed.
		constexpr std::array<std::uint8_t, 19> forward{
			0x48, 0x83, 0xEC, 0x28, 0xFF, 0x15, 0x6E, 0xFD, 0x0A, 0x00,
			0x48, 0x83, 0xC4, 0x28, 0xE9, 0x2D, 0xAD, 0x00, 0x00
		};
		std::array<std::uint8_t, forward.size()> actual{};
		std::uintptr_t saved{};
		if (!ReadOpaqueWitness(module + 0x60380, actual) || actual != forward ||
		    !ReadOpaqueWitness(module + 0x1100F8, saved) || !OpaqueRedirectsTo(saved, expectedThunk) ||
		    !OpaqueRedirectsTo(nativeTarget, module + 0x60380))
			return OpaqueEndCaller::Rejected;
		return OpaqueEndCaller::CausticLight;
	}

	const char* OpaqueEndCallerName(OpaqueEndCaller caller) noexcept
	{
		switch (caller) {
		case OpaqueEndCaller::Native: return "native";
		case OpaqueEndCaller::CausticLight: return "caustic_light";
		case OpaqueEndCaller::Rejected: return "unverified_route";
		default: return "unknown";
		}
	}

	OpaqueCaller VerifyOpaqueCaller(std::uintptr_t caller, std::uintptr_t expectedThunk) noexcept
	{
		const auto image = REL::Module::get().base();
		static const bool addressLibrary = REL::ID(99938).address() == REL::Module::get().base() + 0x12CACD0;
		if (!addressLibrary)
			return OpaqueCaller::Unknown;
		if (caller == image + kFirstOpaqueReturn)
			return OpaqueCaller::Native;

		const auto module = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(L"UnderwaterNG.dll"));
		if (!module || caller != module + 0xDA115)
			return OpaqueCaller::Unknown;
		IMAGE_DOS_HEADER dos{};
		IMAGE_NT_HEADERS64 nt{};
		if (!ReadOpaqueWitness(module, dos) || dos.e_magic != IMAGE_DOS_SIGNATURE ||
		    dos.e_lfanew < 0 || dos.e_lfanew > 0x1000 ||
		    !ReadOpaqueWitness(module + static_cast<std::uintptr_t>(dos.e_lfanew), nt) ||
		    nt.Signature != IMAGE_NT_SIGNATURE || nt.FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
		    nt.FileHeader.TimeDateStamp != 0x0ECA33A0 || nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
		    nt.OptionalHeader.SizeOfImage != 0x225000)
			return OpaqueCaller::UnderwaterRejected;

		// UnderwaterNG 1.0.1.4 loads its saved prior target, forwards all five
		// arguments, then calls RAX. The bytes are independent of ASLR.
		constexpr std::array<std::uint8_t, 56> forward{
			0x48, 0x8B, 0x05, 0xD4, 0x93, 0x13, 0x00, 0x48, 0x85, 0xC0, 0x74, 0x2C,
			0x8B, 0x8C, 0x24, 0x20, 0x01, 0x00, 0x00, 0x89, 0x4C, 0x24, 0x20,
			0x44, 0x8B, 0x8C, 0x24, 0x18, 0x01, 0x00, 0x00, 0x44, 0x8B, 0x84, 0x24, 0x10,
			0x01, 0x00, 0x00, 0x8B, 0x94, 0x24, 0x08, 0x01, 0x00, 0x00, 0x48, 0x8B, 0x8C,
			0x24, 0x00, 0x01, 0x00, 0x00, 0xFF, 0xD0
		};
		std::array<std::uint8_t, forward.size()> actual{};
		std::uintptr_t saved{};
		const auto nativeTarget = Util::VersionedRelocation::GetCallTarget(image + kFirstOpaqueReturn - 5);
		if (!ReadOpaqueWitness(module + 0xDA0DD, actual) || actual != forward ||
		    !ReadOpaqueWitness(module + 0x2134B8, saved) || !OpaqueRedirectsTo(saved, expectedThunk) ||
		    !OpaqueRedirectsTo(nativeTarget, module + 0xD9EF0))
			return OpaqueCaller::UnderwaterRejected;
		return OpaqueCaller::Underwater;
	}

	const char* OpaqueCallerName(OpaqueCaller caller) noexcept
	{
		switch (caller) {
		case OpaqueCaller::Native: return "native";
		case OpaqueCaller::Underwater: return "underwater";
		case OpaqueCaller::UnderwaterRejected: return "underwater_unverified";
		default: return "unknown";
		}
	}

	LabDepthPolicy::ViewStamp DepthStamp()
	{
		auto& targets = globals::game::renderer->GetDepthStencilData().depthStencils;
		return {
			static_cast<uint64_t>(globals::state->frameCount) + 1,
			reinterpret_cast<uintptr_t>(RE::Main::WorldRootCamera()),
			reinterpret_cast<uintptr_t>(targets[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY].texture)
		};
	}

	std::array<float, 19> CameraSnapshot()
	{
		const auto& cache = globals::game::frameBufferCached;
		std::array<float, 19> snapshot{};
		const auto matrix = cache.GetCameraViewProj().Transpose();
		const auto& origin = cache.GetCameraPosAdjust();
		std::memcpy(snapshot.data(), &matrix, 16 * sizeof(float));
		snapshot[16] = origin.x;
		snapshot[17] = origin.y;
		snapshot[18] = origin.z;
		return snapshot;
	}

	void RunLabReplay(bool prepass)
	{
		auto* context = globals::d3d::context;
		auto& finalDepthCopy = globals::game::renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY];
		LabCulling::Frame frame{};
		auto& cached = globals::game::frameBufferCached;
		const auto viewProj = cached.GetCameraViewProj().Transpose();
		static_assert(sizeof(viewProj) == sizeof(frame.worldToClip));
		std::memcpy(frame.worldToClip, &viewProj, sizeof(viewProj));
		const auto& adjust = cached.GetCameraPosAdjust();
		frame.worldOrigin[0] = adjust.x;
		frame.worldOrigin[1] = adjust.y;
		frame.worldOrigin[2] = adjust.z;
		frame.depthBias = .00002f;
		D3D11_TEXTURE2D_DESC desc{};
		REX::W32::AsReal(finalDepthCopy.texture)->GetDesc(&desc);
		frame.width = desc.Width;
		frame.height = desc.Height;

		LabGpuReplay::DepthInput input{};
		input.textureWidth = desc.Width;
		input.textureHeight = desc.Height;
		UINT viewportCount = 0;
		if (prepass)
			viewportCount = witness.viewport ? 1u : 0u;
		else
			context->RSGetViewports(&viewportCount, nullptr);
		input.viewportCount = viewportCount;

		D3D11_VIEWPORT viewport{};
		if (viewportCount == 1) {
			if (prepass)
				viewport = *witness.viewport;
			else
				context->RSGetViewports(&viewportCount, &viewport);
			input.x = viewport.TopLeftX;
			input.y = viewport.TopLeftY;
			input.width = viewport.Width;
			input.height = viewport.Height;
		}

		const auto& dynamicResolution = cached.GetDynamicResolutionParams1();
		input.dynamicScaleX = dynamicResolution.x;
		input.dynamicScaleY = dynamicResolution.y;
		const bool dynamicViewport = dynamicResolution.x > 0.f && dynamicResolution.y > 0.f &&
			(dynamicResolution.x < .9999f || dynamicResolution.y < .9999f);

		const auto projection = cached.GetCameraProj().Transpose();
		float projectionValues[16];
		static_assert(sizeof(projection) == sizeof(projectionValues));
		std::memcpy(projectionValues, &projection, sizeof(projectionValues));
		const bool depthOrderKnown = globals::game::cameraNear && globals::game::cameraFar &&
			LabCulling::SetDepthOrder(frame, projectionValues, *globals::game::cameraNear, *globals::game::cameraFar);

		if (REL::Module::IsVR())
			input.unavailableReason = "stereo depth requires per-eye viewports";
		else if (viewportCount != 1)
			input.unavailableReason = "expected one active opaque viewport";
		else if (!LabCulling::SetViewport(frame, viewport))
			input.unavailableReason = "invalid opaque viewport or depth range";
		else if (dynamicViewport &&
			(viewport.TopLeftX != 0.f || viewport.TopLeftY != 0.f ||
			 std::abs(viewport.Width - static_cast<float>(desc.Width) * dynamicResolution.x) > 2.f ||
			 std::abs(viewport.Height - static_cast<float>(desc.Height) * dynamicResolution.y) > 2.f))
			input.unavailableReason = "opaque viewport differs from dynamic-resolution camera metadata";
		else if (!depthOrderKnown)
			input.unavailableReason = "could not validate the camera depth convention";

		auto* source = REX::W32::AsReal(finalDepthCopy.depthSRV);
		if (prepass) {
			source = witness.source.Acquire(DepthStamp(), true, globals::state->inWorld);
			if (!source)
				input.unavailableReason = witness.published ? "prepass stamp changed" : witness.status;
			else if (witness.camera != CameraSnapshot())
				input.unavailableReason = "prepass world matrix or origin changed";
		}
		if (prepass && LabIndirect::WantsPrepass())
			LabIndirect::PrepareVisibility(context, frame, source, input.unavailableReason);
		else
			LabGpuReplay::RunFrame(context, frame, source, input, prepass);
	}
}

void Deferred::DiscardLabPrepass()
{
	witness.viewport.reset();
	if (witness.published) {
		witness.source.Clear();
		witness.published = false;
	}
	witness.status = "missing RenderDepth publication";
}

void Deferred::PublishLabPrepass()
{
	DiscardLabPrepass();
	witness.viewport = LabDepth::TakePrepassViewport();
	auto& targets = globals::game::renderer->GetDepthStencilData().depthStencils;
	auto& depth = targets[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
	auto& copy = targets[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY];
	auto& terrain = globals::features::terrainBlending;
	auto* source = terrain.loaded && terrain.settings.Enabled ?
		terrain.prepassSRVBackup : REX::W32::AsReal(copy.depthSRV);
	witness.status = "prepass SRV is not the engine post-Z copy";
	if (!source || !copy.texture)
		return;
	Microsoft::WRL::ComPtr<ID3D11Resource> resource;
	source->GetResource(resource.GetAddressOf());
	if (resource.Get() != REX::W32::AsReal(copy.texture))
		return;

	witness.status = "prepass resource, sample count or world camera unsupported";
	witness.camera = CameraSnapshot();
	witness.published = witness.source.Publish(DepthStamp(), source, REX::W32::AsReal(depth.views[0]),
		!REL::Module::IsVR() && !globals::state->IsMainOrLoadingMenuOpen());
}

void Deferred::DeferredPasses()
{
	ZoneScoped;
	TracyD3D11Zone(globals::state->tracyCtx, "Deferred");

	auto renderer = globals::game::renderer;
	auto context = globals::d3d::context;

	{
		ID3D11Buffer* buffers[1] = { *globals::game::perFrame };
		context->CSSetConstantBuffers(12, 1, buffers);
	}

	auto specular = renderer->GetRuntimeData().renderTargets[SPECULAR];
	auto albedo = renderer->GetRuntimeData().renderTargets[ALBEDO];
	auto normalRoughness = renderer->GetRuntimeData().renderTargets[NORMALROUGHNESS];
	auto masks = renderer->GetRuntimeData().renderTargets[MASKS];
	auto masks2 = renderer->GetRuntimeData().renderTargets[MASKS2];

	auto main = renderer->GetRuntimeData().renderTargets[forwardRenderTargets[0]];
	auto normals = renderer->GetRuntimeData().renderTargets[forwardRenderTargets[2]];
	auto depth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
	// Publish the finished opaque depth before any post-geometry pass reads it. The z-prepass
	// depth omits alpha-tested geometry (rocks, cliffs, road edges), so SSGI, SSS and the
	// composite would otherwise see the background where those objects stand. Water also
	// samples this copy for edge fade and refraction.
	auto finalDepthCopy = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY];
	context->CopyResource(REX::W32::AsReal(finalDepthCopy.texture), REX::W32::AsReal(depth.texture));
	sceneDepthFinal = true;
	if (LabGpuReplay::Busy() && !LabGpuReplay::PrepassRequested())
		RunLabReplay(false);
	auto reflectance = renderer->GetRuntimeData().renderTargets[REFLECTANCE];

	auto motionVectors = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMOTION_VECTOR];

	bool interior = Util::IsInterior();

	auto& skylighting = globals::features::skylighting;

	auto& ssgi = globals::features::screenSpaceGI;
	if (ssgi.loaded)
		ssgi.DrawSSGI();
	auto [ssgi_ao, ssgi_y, ssgi_cocg, ssgi_gi_spec] = ssgi.GetOutputTextures();

	auto dispatchCount = Util::GetScreenDispatchCount(true);

	auto& sss = globals::features::subsurfaceScattering;
	if (sss.loaded)
		sss.DrawSSS();

	auto& dynamicCubemaps = globals::features::dynamicCubemaps;
	if (dynamicCubemaps.loaded)
		dynamicCubemaps.UpdateCubemap();

	auto& ibl = globals::features::ibl;

	auto& physSky = globals::features::physicalSky;

	// Matches SKYLIGHTING_COVERAGE_REGISTER in DeferredCompositeCS.hlsl; t16-t20 are physical sky
	constexpr UINT SKYLIGHTING_COVERAGE_SLOT = 21;

	// Deferred Composite
	{
		TracyD3D11Zone(globals::state->tracyCtx, "Deferred Composite");

		const bool skylightingReady = skylighting.loaded && skylighting.texProbeArray;
		ID3D11ShaderResourceView* skylightingProbes = skylightingReady ? skylighting.texProbeArray->srv.get() : nullptr;
		ID3D11ShaderResourceView* srvs[]{
			REX::W32::AsReal(specular.SRV),                                                       // t0  SpecularTexture
			REX::W32::AsReal(albedo.SRV),                                                         // t1  AlbedoTexture
			REX::W32::AsReal(normalRoughness.SRV),                                                // t2  NormalRoughnessTexture
			REX::W32::AsReal(masks.SRV),                                                          // t3  MasksTexture
			dynamicCubemaps.loaded ? Util::GetCurrentSceneDepthSRV(false) : nullptr,              // t4  DepthTexture (24/32-bit; HLSL type baked at compile via TERRAIN_BLENDING)
			dynamicCubemaps.loaded ? REX::W32::AsReal(reflectance.SRV) : nullptr,                 // t5  ReflectanceTexture
			dynamicCubemaps.loaded ? dynamicCubemaps.envTexture->srv.get() : nullptr,             // t6  EnvTexture
			dynamicCubemaps.loaded ? dynamicCubemaps.envReflectionsTexture->srv.get() : nullptr,  // t7  EnvReflectionsTexture
			dynamicCubemaps.loaded ? skylightingProbes : nullptr,                                 // t8  SkylightingProbeArray
			REX::W32::AsReal(masks2.SRV),                                                         // t9  Masks2Texture (vertexAO in .x)
			ssgi_ao,                                                                              // t10 SsgiAoTexture
			ssgi_y,                                                                               // t11 SsgiYTexture
			ssgi_cocg,                                                                            // t12 SsgiCoCgTexture
			ssgi_gi_spec,                                                                         // t13 SsgiSpecularTexture
			ibl.loaded ? ibl.envIBLTexture->srv.get() : nullptr,                                  // t14 EnvIBLTexture
			ibl.loaded ? ibl.skyIBLTexture->srv.get() : nullptr,                                  // t15 SkyIBLTexture
			physSky.loaded ? physSky.texApLut->srv.get() : nullptr,
			physSky.loaded ? physSky.texApShadow->srv.get() : nullptr,
			physSky.loaded && physSky.texVolTr ? physSky.texVolTr->srv.get() : nullptr,
			physSky.loaded && physSky.texVolLum ? physSky.texVolLum->srv.get() : nullptr,
			physSky.loaded && physSky.texShadowVolume ? physSky.texShadowVolume->srv.get() : nullptr,
		};
		ID3D11ShaderResourceView* skylightingCoverageSrvs[2]{
			skylightingReady ? skylighting.texProbeCoverage->srv.get() : nullptr,    // t21 SkylightingProbeCoverage
			skylightingReady ? skylighting.texZenithOcclusion->srv.get() : nullptr,  // t22 SkylightingZenithDepth
		};

		ID3D11SamplerState* samplers[]{
			dynamicCubemaps.loaded ? linearSampler : nullptr,
			physSky.loaded ? physSky.sampSv.get() : nullptr,
		};
		context->CSSetSamplers(0, ARRAYSIZE(samplers), samplers);

		context->CSSetShaderResources(0, ARRAYSIZE(srvs), srvs);
		context->CSSetShaderResources(SKYLIGHTING_COVERAGE_SLOT, ARRAYSIZE(skylightingCoverageSrvs), skylightingCoverageSrvs);
		globals::features::viewAtmosphere.Bind(true);

		ID3D11UnorderedAccessView* uavs[3]{ REX::W32::AsReal(main.UAV), REX::W32::AsReal(normals.UAV), REX::W32::AsReal(motionVectors.UAV) };
		context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);

		auto shader = interior ? GetComputeMainCompositeInterior() : GetComputeMainComposite();
		context->CSSetShader(shader, nullptr, 0);

		{
			TracyD3D11Zone(globals::state->tracyCtx, "Deferred Composite - Dispatch");
			globals::profiler->BeginPass("DeferredComposite");
			context->Dispatch(dispatchCount.x, dispatchCount.y, 1);
			globals::profiler->EndPass();
		}
	}

	// Clear
	{
		ID3D11ShaderResourceView* views[21]{};
		context->CSSetShaderResources(0, ARRAYSIZE(views), views);
		context->CSSetShaderResources(SKYLIGHTING_COVERAGE_SLOT, 2, views);

		ID3D11UnorderedAccessView* uavs[3]{ nullptr, nullptr, nullptr };
		context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);

		ID3D11Buffer* buffers[1] = { nullptr };
		context->CSSetConstantBuffers(12, 1, buffers);

		ID3D11SamplerState* samplers[2]{ nullptr, nullptr };
		context->CSSetSamplers(0, ARRAYSIZE(samplers), samplers);

		context->CSSetShader(nullptr, nullptr, 0);
	}

	if (dynamicCubemaps.loaded)
		dynamicCubemaps.PostDeferred();

	if (globals::features::effects11.loaded) {
		globals::features::effects11.DrawVolumetricRays();
		globals::features::effects11.DrawSunRays();
	}
}

bool FramePipeline::PassTiming::GBufferSplitActive() noexcept
{
	return gbufferSplit;
}

void Deferred::EndDeferred()
{
	if (!deferredPass)
		return;

	auto shadowState = globals::game::shadowState;
	auto& renderTargets = shadowState->GetRuntimeData().renderTargets;
	auto& stateUpdateFlags = shadowState->GetRuntimeData().stateUpdateFlags;

	FramePipeline::PassTiming::End(gbufferTiming);
	gbufferTiming = {};
	gbufferTailTiming = {};
	gbufferSplit = false;
	// Do not render to our targets past this point
	for (uint i = 0; i < 4; i++) {
		renderTargets[i] = forwardRenderTargets[i];
	}

	for (uint i = 4; i < 8; i++) {
		renderTargets[i] = RE::RENDER_TARGET::kNONE;
	}

	auto context = globals::d3d::context;
	context->OMSetRenderTargets(0, nullptr, nullptr);  // Unbind all bound render targets

	DeferredPasses();  // Perform deferred passes and composite forward buffers

	stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);  // Run OMSetRenderTargets again

	deferredPass = false;

	ResetBlendStates();
}

void Deferred::OverrideBlendStates()
{
	auto blendStates = BlendStates::GetSingleton();

	static std::once_flag setup;
	std::call_once(setup, [&]() {
		auto device = globals::d3d::device;

		for (int a = 0; a < 7; a++) {
			for (int b = 0; b < 2; b++) {
				for (int c = 0; c < 13; c++) {
					for (int d = 0; d < 2; d++) {
						forwardBlendStates[a][b][c][d] = blendStates->a[a][b][c][d];

						if (auto blendState = forwardBlendStates[a][b][c][d]) {
							D3D11_BLEND_DESC blendDesc;
							forwardBlendStates[a][b][c][d]->GetDesc(&blendDesc);

							blendDesc.IndependentBlendEnable = true;

							// Default to original blending method
							for (int i = 1; i < 8; i++) {
								blendDesc.RenderTarget[i].BlendEnable = blendDesc.RenderTarget[0].BlendEnable;
								blendDesc.RenderTarget[i].SrcBlend = blendDesc.RenderTarget[0].SrcBlend;
								blendDesc.RenderTarget[i].DestBlend = blendDesc.RenderTarget[0].DestBlend;
								blendDesc.RenderTarget[i].BlendOp = blendDesc.RenderTarget[0].BlendOp;
								blendDesc.RenderTarget[i].SrcBlendAlpha = blendDesc.RenderTarget[0].SrcBlendAlpha;
								blendDesc.RenderTarget[i].DestBlendAlpha = blendDesc.RenderTarget[0].DestBlendAlpha;
								blendDesc.RenderTarget[i].BlendOpAlpha = blendDesc.RenderTarget[0].BlendOpAlpha;
								blendDesc.RenderTarget[i].RenderTargetWriteMask = blendDesc.RenderTarget[0].RenderTargetWriteMask;
							}

							// Normals and motion vectors must use alpha blending
							for (int i = 1; i < 3; i++) {
								blendDesc.RenderTarget[i].BlendEnable = blendDesc.RenderTarget[0].BlendEnable;
								blendDesc.RenderTarget[i].SrcBlend = D3D11_BLEND_SRC_ALPHA;
								blendDesc.RenderTarget[i].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
								blendDesc.RenderTarget[i].BlendOp = D3D11_BLEND_OP_ADD;
								blendDesc.RenderTarget[i].SrcBlendAlpha = D3D11_BLEND_SRC_ALPHA;
								blendDesc.RenderTarget[i].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
								blendDesc.RenderTarget[i].BlendOpAlpha = D3D11_BLEND_OP_ADD;
								blendDesc.RenderTarget[i].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
							}

							DX::ThrowIfFailed(device->CreateBlendState(&blendDesc, &deferredBlendStates[a][b][c][d]));
						} else {
							deferredBlendStates[a][b][c][d] = nullptr;
						}
					}
				}
			}
		}
	});

	// Set modified blend states
	for (int a = 0; a < 7; a++) {
		for (int b = 0; b < 2; b++) {
			for (int c = 0; c < 13; c++) {
				for (int d = 0; d < 2; d++) {
					blendStates->a[a][b][c][d] = deferredBlendStates[a][b][c][d];
				}
			}
		}
	}

	globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_BLEND);
}

void Deferred::ResetBlendStates()
{
	auto blendStates = BlendStates::GetSingleton();

	// Restore modified blend states
	for (int a = 0; a < 7; a++) {
		for (int b = 0; b < 2; b++) {
			for (int c = 0; c < 13; c++) {
				for (int d = 0; d < 2; d++) {
					blendStates->a[a][b][c][d] = forwardBlendStates[a][b][c][d];
				}
			}
		}
	}

	globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_BLEND);
}

template <typename T>
void Deferred::SetShadowCascadeParameters(T& lightData, DirectionalShadowLightData& dd)
{
	const auto count = std::min(lightData.shadowmapDescriptors.size(), static_cast<uint32_t>(std::size(dd.ShadowProj)));
	for (uint32_t i = 0; i < count; i++) {
		auto proj = DirectX::XMLoadFloat4x4(reinterpret_cast<const DirectX::XMFLOAT4X4*>(&lightData.shadowmapDescriptors[i].lightTransform));
		DirectX::XMStoreFloat4x4(&dd.ShadowProj[i], proj);

		DirectX::XMMATRIX invProj = DirectX::XMMatrixInverse(nullptr, proj);
		DirectX::XMStoreFloat4x4(&dd.InvShadowProj[i], invProj);
	}
}

void Deferred::CopyShadowLightData()
{
	ZoneScoped;
	TracyD3D11Zone(globals::state->tracyCtx, "CopyShadowLightData");
	directionalShadowDataFrame = UINT32_MAX;

	auto* shadowSceneNode = globals::game::smState->shadowSceneNode[0];
	if (!shadowSceneNode)
		return;

	auto* sunShadowLight = shadowSceneNode->GetRuntimeData().sunShadowDirLight;
	if (!sunShadowLight)
		return;

	DirectionalShadowLightData dd{};
	auto context = globals::d3d::context;

	auto& dirData = sunShadowLight->GetShadowDirectionalLightRuntimeData();
	dd.EndSplitDistances = { dirData.endSplitDistances[0], dirData.endSplitDistances[1] };
	dd.StartSplitDistances = { dirData.startSplitDistances[0], dirData.startSplitDistances[1] };

	SetShadowCascadeParameters(sunShadowLight->GetRuntimeData(), dd);

	D3D11_MAPPED_SUBRESOURCE mapped{};
	DX::ThrowIfFailed(context->Map(directionalShadowLights->resource.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
	memcpy(mapped.pData, &dd, sizeof(DirectionalShadowLightData));
	context->Unmap(directionalShadowLights->resource.get(), 0);
	directionalShadowDataFrame = globals::state->frameCount;

	ID3D11ShaderResourceView* srv = directionalShadowLights->srv.get();
	context->PSSetShaderResources(98, 1, &srv);
}

void Deferred::CaptureDirectionalShadowMap()
{
	directionalShadowMap = nullptr;
	directionalShadowMapFrame = UINT32_MAX;
	if (!globals::state->HasDirectionalShadows())
		return;

	winrt::com_ptr<ID3D11ShaderResourceView> shadowMap;
	globals::d3d::context->PSGetShaderResources(4, 1, shadowMap.put());
	if (!shadowMap)
		return;

	D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
	shadowMap->GetDesc(&desc);
	if (desc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2DARRAY || desc.Texture2DArray.ArraySize < 2)
		return;

	directionalShadowMap = std::move(shadowMap);
	directionalShadowMapFrame = globals::state->frameCount;
}

ID3D11ShaderResourceView* Deferred::GetDirectionalShadowMap() const
{
	const auto frame = globals::state->frameCount;
	return globals::state->HasDirectionalShadows() && directionalShadowMapFrame == frame && directionalShadowDataFrame == frame ?
	           directionalShadowMap.get() :
	           nullptr;
}

void Deferred::ClearShaderCache()
{
	if (mainCompositeCS) {
		mainCompositeCS->Release();
		mainCompositeCS = nullptr;
	}
	if (mainCompositeInteriorCS) {
		mainCompositeInteriorCS->Release();
		mainCompositeInteriorCS = nullptr;
	}
}

void Deferred::Hooks::PostWater_SetCamera::thunk(void* graphicsState, RE::NiCamera* camera, uint32_t flags)
{
	func(graphicsState, camera, flags);
	globals::features::viewAtmosphere.CompositeAfterWater();
}

void Deferred::Hooks::InstallPostWaterHook()
{
	const auto address = REL::RelocationID(99939, 106584).address();
	DWORD64 imageBase = 0;
	const auto* entry = RtlLookupFunctionEntry(address, &imageBase, nullptr);
	if (!entry) {
		logger::error("Deferred post-water function bounds were not found; retaining existing composition.");
		return;
	}
	constexpr std::array<uint8_t, 19> pattern = { 0x48, 0x8B, 0x53, 0x10, 0x48, 0x8D, 0x0D, 0, 0, 0, 0, 0x44, 0x8B, 0xC7, 0xE8, 0, 0, 0, 0 };
	std::uintptr_t callSite = 0;
	for (auto p = address; p + pattern.size() <= imageBase + entry->EndAddress; ++p) {
		const auto* bytes = reinterpret_cast<const uint8_t*>(p);
		bool match = true;
		for (size_t i = 0; i < pattern.size(); ++i)
			if ((i < 7 || (i >= 11 && i < 15)) && bytes[i] != pattern[i])
				match = false;
		if (!match)
			continue;
		if (callSite) {
			logger::error("Deferred post-water boundary is ambiguous; retaining existing composition.");
			return;
		}
		callSite = p + 14;
	}
	if (!callSite) {
		logger::error("Deferred post-water boundary was not found; retaining existing composition.");
		return;
	}
	const auto cameraTarget = callSite + 5 + *reinterpret_cast<const int32_t*>(callSite + 1);
	if (cameraTarget != REL::RelocationID(75694, 77503).address()) {
		logger::error("Deferred post-water camera call was modified; retaining existing composition.");
		return;
	}
	stl::write_thunk_call<PostWater_SetCamera>(callSite);
	globals::deferred->postWaterHookInstalled = true;
}

ID3D11ComputeShader* Deferred::GetComputeMainComposite()
{
	const bool ssgiSpecular = globals::features::screenSpaceGI.settings.EnableExperimentalSpecularGI;
	if (ssgiSpecular != mainCompositeSsgiSpecular) {
		mainCompositeSsgiSpecular = ssgiSpecular;
		if (mainCompositeCS) {
			mainCompositeCS->Release();
			mainCompositeCS = nullptr;
		}
	}

	if (!mainCompositeCS) {
		logger::debug("Compiling DeferredCompositeCS");

		std::vector<std::pair<const char*, const char*>> defines;

		if (globals::features::dynamicCubemaps.loaded)
			defines.push_back({ "DYNAMIC_CUBEMAPS", nullptr });

		if (globals::features::skylighting.loaded)
			defines.push_back({ "SKYLIGHTING", nullptr });

		if (globals::features::screenSpaceGI.loaded) {
			defines.push_back({ "SSGI", nullptr });
			if (ssgiSpecular)
				defines.push_back({ "SSGI_SPECULAR", nullptr });
		}

		if (globals::features::ibl.loaded)
			defines.push_back({ "IBL", nullptr });

		if (globals::features::physicalSky.loaded)
			defines.push_back({ "PHYSICAL_SKY", nullptr });

		// TERRAIN_BLENDING flips DepthTexture's HLSL type from `Texture2D<unorm float>`
		// (R24_UNORM_X8_TYPELESS game depth) to `Texture2D<float>` (R32_FLOAT blendedDepth).
		if (globals::features::terrainBlending.loaded)
			defines.push_back({ "TERRAIN_BLENDING", nullptr });

		mainCompositeCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\DeferredCompositeCS.hlsl", defines, "cs_5_0"));
	}
	return mainCompositeCS;
}

ID3D11ComputeShader* Deferred::GetComputeMainCompositeInterior()
{
	const bool ssgiSpecular = globals::features::screenSpaceGI.settings.EnableExperimentalSpecularGI;
	if (ssgiSpecular != mainCompositeInteriorSsgiSpecular) {
		mainCompositeInteriorSsgiSpecular = ssgiSpecular;
		if (mainCompositeInteriorCS) {
			mainCompositeInteriorCS->Release();
			mainCompositeInteriorCS = nullptr;
		}
	}

	if (!mainCompositeInteriorCS) {
		logger::debug("Compiling DeferredCompositeCS INTERIOR");

		std::vector<std::pair<const char*, const char*>> defines;
		defines.push_back({ "INTERIOR", nullptr });

		if (globals::features::dynamicCubemaps.loaded)
			defines.push_back({ "DYNAMIC_CUBEMAPS", nullptr });

		if (globals::features::screenSpaceGI.loaded) {
			defines.push_back({ "SSGI", nullptr });
			if (ssgiSpecular)
				defines.push_back({ "SSGI_SPECULAR", nullptr });
		}

		if (globals::features::ibl.loaded)
			defines.push_back({ "IBL", nullptr });

		// TERRAIN_BLENDING flips DepthTexture's HLSL type from `Texture2D<unorm float>`
		// (R24_UNORM_X8_TYPELESS game depth) to `Texture2D<float>` (R32_FLOAT blendedDepth).
		if (globals::features::terrainBlending.loaded)
			defines.push_back({ "TERRAIN_BLENDING", nullptr });

		mainCompositeInteriorCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\DeferredCompositeCS.hlsl", defines, "cs_5_0"));
	}
	return mainCompositeInteriorCS;
}

void Deferred::Hooks::Main_RenderShadowMaps::thunk()
{
	func();
	globals::deferred->EarlyPrepasses();
};

void Deferred::Hooks::Main_RenderWorld::thunk(bool a1)
{
	labOpaque.reset();
	gbufferTiming = {};
	gbufferTailTiming = {};
	gbufferSplit = false;
	auto* const state = globals::state;
	state->permutationData.ExtraShaderDescriptor |= static_cast<uint32_t>(State::ExtraShaderDescriptors::InWorld);
	state->inWorld = true;
	state->worldRenderedThisFrame = true;
	func(a1);

	labOpaque.reset();
	gbufferTiming = {};
	gbufferTailTiming = {};
	gbufferSplit = false;
	state->inWorld = false;
	state->permutationData.ExtraShaderDescriptor &= ~static_cast<uint32_t>(State::ExtraShaderDescriptors::InWorld);
};

void Deferred::Hooks::Main_RenderWorld_Start::thunk(RE::BSBatchRenderer* This, uint32_t StartRange, uint32_t EndRanges, uint32_t RenderFlags, int GeometryGroup)
{
	Profiler::DiagnosticToken first;
	bool splitEntry = false;
	if (globals::shaderCache->IsEnabled() && globals::state->inWorld) {
		// Here is where the first opaque objects start rendering
		globals::deferred->StartDeferred();
		if (LabGpuReplay::PrepassRequested()) {
			RunLabReplay(true);
			Deferred::DiscardLabPrepass();
		}
		if (LabIndirect::Active() && !labOpaque)
			labOpaque.emplace(globals::d3d::context);
		if (!gbufferTiming && globals::deferred->deferredPass) {
			gbufferTiming = FramePipeline::PassTiming::Begin("FramePipelineGPU::MainGBuffer");
			if (FramePipeline::PassTiming::Requested()) {
				const bool requested = FramePipeline::PassTiming::GBufferSplitRequested();
				const auto caller = reinterpret_cast<std::uintptr_t>(_ReturnAddress());
				const auto provider = requested ? VerifyOpaqueCaller(caller,
					reinterpret_cast<std::uintptr_t>(&Main_RenderWorld_Start::thunk)) : OpaqueCaller::Unknown;
				const bool expectedRange = StartRange == 1 && EndRanges == 0x5C00002F && GeometryGroup == -1;
				const bool admitted = requested && gbufferTiming && expectedRange &&
					(provider == OpaqueCaller::Native || provider == OpaqueCaller::Underwater);
				if (admitted)
					first = FramePipeline::PassTiming::Begin("FramePipelineGPU::GBufferFirstOpaqueBatch");
				gbufferSplit = splitEntry = static_cast<bool>(first);
				static thread_local bool reported = false;
				if (gbufferTiming && !std::exchange(reported, true))
					logger::info("GBufferSplit entry requested={} caller={:#x} provider={} range={} admitted={} firstToken={}",
						requested, caller, OpaqueCallerName(provider), expectedRange, admitted, splitEntry);
			}
		}
	}

	func(This, StartRange, EndRanges, RenderFlags, GeometryGroup);  // RenderBatches
	if (splitEntry) {
		FramePipeline::PassTiming::End(first);
		gbufferTailTiming = FramePipeline::PassTiming::Begin("FramePipelineGPU::GBufferOtherOpaque");
	}
};

void Deferred::Hooks::Main_RenderWorld_BlendedDecals::thunk(RE::BSShaderAccumulator* This, uint32_t RenderFlags)
{
	bool split = false;
	if (gbufferSplit) {
		const auto caller = reinterpret_cast<std::uintptr_t>(_ReturnAddress());
		const auto provider = VerifyOpaqueEndCaller(caller,
			reinterpret_cast<std::uintptr_t>(&Main_RenderWorld_BlendedDecals::thunk));
		const auto tail = std::exchange(gbufferTailTiming, {});
		const bool paired = gbufferTiming && tail && gbufferTiming.epoch == tail.epoch && globals::state->inWorld;
		split = paired && (provider == OpaqueEndCaller::Native || provider == OpaqueEndCaller::CausticLight);
		if (split) {
			FramePipeline::PassTiming::End(tail);
		} else {
			// An incomplete diagnostic is discarded by the profiler at collection.
			gbufferSplit = false;
		}
		static thread_local bool reportedAccepted = false, reportedRejected = false;
		auto& reported = split ? reportedAccepted : reportedRejected;
		if (!std::exchange(reported, true))
			logger::info("GBufferSplit end caller={:#x} provider={} native={} tailToken={} paired={} admitted={}",
				caller, OpaqueEndCallerName(provider), provider == OpaqueEndCaller::Native,
				static_cast<bool>(tail), paired, split);
	}
	labOpaque.reset();
	auto deferred = globals::deferred;

	if (globals::shaderCache->IsEnabled() && globals::state->inWorld) {
		auto& terrainBlending = globals::features::terrainBlending;
		// Defer terrain rendering until after everything else
		if (terrainBlending.loaded && terrainBlending.settings.Enabled) {
			const auto terrain = split ?
				FramePipeline::PassTiming::Begin("FramePipelineGPU::GBufferTerrainReplay") : Profiler::DiagnosticToken{};
			terrainBlending.RenderTerrainBlendingPasses();
			FramePipeline::PassTiming::End(terrain);
		}
	}

	// Deferred blended decals
	const auto decals = split ?
		FramePipeline::PassTiming::Begin("FramePipelineGPU::GBufferBlendedDecals") : Profiler::DiagnosticToken{};
	func(This, RenderFlags);
	FramePipeline::PassTiming::End(decals);

	deferred->EndDeferred();

	// Copy depth from before water, unless DeferredPasses already did
	if (!deferred->sceneDepthFinal) {
		auto renderer = globals::game::renderer;
		auto context = globals::d3d::context;

		auto depth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
		auto depthCopy = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY];

		context->CopyResource(REX::W32::AsReal(depthCopy.texture), REX::W32::AsReal(depth.texture));
	}

	// After this point, water starts rendering
};

void Deferred::Hooks::BSCubeMapCamera_RenderCubemap::thunk(RE::NiAVObject* camera, int a2, bool a3, bool a4, bool a5)
{
	auto deferred = globals::deferred;
	auto state = globals::state;

	deferred->ReflectionsPrepasses();
	state->permutationData.ExtraShaderDescriptor |= static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections);
	func(camera, a2, a3, a4, a5);
	globals::features::viewAtmosphere.Unbind();
	state->permutationData.ExtraShaderDescriptor &= ~static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections);
}

void Deferred::Hooks::Main_RenderFirstPersonView::thunk(bool a1, bool a2)
{
	auto* const state = globals::state;
	state->permutationData.ExtraShaderDescriptor |= static_cast<uint32_t>(State::ExtraShaderDescriptors::InWorld);
	func(a1, a2);
	state->permutationData.ExtraShaderDescriptor &= ~static_cast<uint32_t>(State::ExtraShaderDescriptors::InWorld);
}

void Deferred::Hooks::Renderer_ResetState::thunk(void* This)
{
	func(This);
	VanillaBinding::BindSharedConstantBuffers();
}
