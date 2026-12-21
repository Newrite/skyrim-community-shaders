#pragma once

// Included by TruePBR.cpp and ShaderCache.cpp after the project PCH.
#include "Globals.h"
#include "IdentityMaterialReflection.h"
#include "State.h"
#include "Utils/D3D.h"

#include <d3d11shader.h>
#include <fstream>
#include <string_view>

namespace PbrMaterialVs
{
	enum class Mode { Off, Observe, Apply };

	inline Mode ConfiguredMode()
	{
		static const auto mode = [] {
			if (REL::Module::get().version() != SKSE::RUNTIME_SSE_1_5_97)
				return Mode::Off;
			const bool observe = bool(std::ifstream(R"(Data\SKSE\Plugins\CommunityShaders\PbrIdentityVSObserve.enable)"));
			const bool apply = bool(std::ifstream(R"(Data\SKSE\Plugins\CommunityShaders\PbrIdentityVSApply.enable)"));
			return observe == apply ? Mode::Off : observe ? Mode::Observe : Mode::Apply;
		}();
		return mode;
	}

	inline constexpr GUID ProofKey{ 0xd0509cf9, 0x4f1b, 0x41fb, { 0x83,0x0f,0x42,0x3a,0x2d,0xbc,0x83,0x81 } };
	inline constexpr std::uint32_t Proof = 2;
	static_assert(static_cast<unsigned>(RE::BSGraphics::ConstantGroupLevel::PerMaterial) == slot);

	inline void Mark(ID3D11VertexShader* shader)
	{
		if (shader)
			(void)shader->SetPrivateData(ProofKey, sizeof(Proof), &Proof);
	}

	inline winrt::com_ptr<ID3D11Buffer> identityBuffer;
	inline ID3D11DeviceContext* ownerContext{};
	inline ID3D11Device* ownerDevice{};

	inline void Initialize()
	{
		identityBuffer = nullptr;
		ownerContext = nullptr;
		ownerDevice = nullptr;
		if (ConfiguredMode() == Mode::Off || !globals::d3d::device || !globals::d3d::context ||
			globals::d3d::context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
			return;
		ownerDevice = globals::d3d::device;
		ownerContext = globals::d3d::context;
		if (ConfiguredMode() == Mode::Observe) {
			logger::info("[PBR material VS] observe armed on renderer resource owner");
			return;
		}
		const auto data = IdentityPayload();
		const D3D11_BUFFER_DESC desc{ occupiedBytes, D3D11_USAGE_IMMUTABLE, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
		const D3D11_SUBRESOURCE_DATA copy{ data.data(), 0, 0 };
		if (SUCCEEDED(ownerDevice->CreateBuffer(&desc, &copy, identityBuffer.put())) && identityBuffer) {
			Util::SetResourceName(identityBuffer.get(), "TruePBR::IdentityVSPerMaterial");
			logger::info("[PBR material VS] apply armed on renderer resource owner");
		} else {
			logger::warn("[PBR material VS] immutable buffer creation failed; keeping native writer");
		}
	}

	struct Counts
	{
		std::uint64_t object{}, identity{}, owner{}, nativeCompatible{}, certified{}, bound{}, applied{}, changed{};
	};
	inline thread_local Counts counts;

	struct Selection
	{
		ID3D11VertexShader* shader{};
		const RE::BSLightingShader* technique{};
		ID3D11DeviceContext* context{};
		const void* nativeVSBuffer{};
		const void* nativePSBuffer{};
	};

	inline bool CurrentOwner(ID3D11DeviceContext* context) noexcept
	{
		if (!context || context != ownerContext || context != globals::d3d::context || !ownerDevice ||
			ownerDevice != globals::d3d::device)
			return false;
		const auto* main = RE::Main::GetSingleton();
		return main && main->GetMainRuntimeData().threadID == GetCurrentThreadId();
	}

	inline const RE::BSGraphics::VertexShader* SelectedShader(const RE::BSLightingShader* technique) noexcept
	{
		const auto* state = globals::state;
		if (state->currentShader != technique || !state->customVertexShader ||
			state->customVertexShader->id != state->modifiedVertexDescriptor)
			return nullptr;
		return state->customVertexShader;
	}

	inline Selection Select(Transform payload, ID3D11DeviceContext* context, const RE::BSLightingShader* technique)
	{
		if (ConfiguredMode() == Mode::Off)
			return {};
		if ((++counts.object & 0xfff) == 0) {
			logger::info("[PBR material VS] object={} identity={} owner={} nativeCompatible={} certified={} bound={} "
				"applied={} changed={}", counts.object, counts.identity, counts.owner, counts.nativeCompatible,
				counts.certified, counts.bound, counts.applied, counts.changed);
		}
		if (!Identity(payload))
			return {};
		++counts.identity;
		if (!CurrentOwner(context))
			return {};
		++counts.owner;
		auto* nativeVs = *globals::game::currentVertexShader;
		auto* nativePs = *globals::game::currentPixelShader;
		const auto* selectedVs = SelectedShader(technique);
		if (!nativeVs || !nativePs || !selectedVs || !EligibleNativeBinding(nativeVs->constantBuffers[slot].buffer,
			nativePs->constantBuffers[slot].buffer, nativeVs->constantTable[11], context, globals::d3d::context))
			return {};
		++counts.nativeCompatible;
		auto* const realVs = REX::W32::AsReal(selectedVs->shader);
		std::uint32_t proof{};
		UINT size = sizeof(proof);
		if (!realVs || FAILED(realVs->GetPrivateData(ProofKey, &size, &proof)) || size != sizeof(proof) || proof != Proof)
			return {};
		++counts.certified;
		if (ConfiguredMode() == Mode::Apply && !identityBuffer)
			return {};
		return { realVs, technique, context, nativeVs->constantBuffers[slot].buffer, nativePs->constantBuffers[slot].buffer };
	}

	inline bool ShouldBind(const Selection& selection, Transform payload)
	{
		if (!selection.shader || !selection.context)
			return false;
		auto* nativeVs = *globals::game::currentVertexShader;
		auto* nativePs = *globals::game::currentPixelShader;
		const auto* selected = SelectedShader(selection.technique);
		if (!Identity(payload) || !CurrentOwner(selection.context) || !selected ||
			REX::W32::AsReal(selected->shader) != selection.shader ||
			!nativeVs || !nativePs || nativeVs->constantTable[11] != constantWord ||
			nativeVs->constantBuffers[slot].buffer != selection.nativeVSBuffer ||
			nativePs->constantBuffers[slot].buffer != selection.nativePSBuffer) {
			++counts.changed;
			return false;
		}
		winrt::com_ptr<ID3D11VertexShader> bound;
		selection.context->VSGetShader(bound.put(), nullptr, nullptr);
		if (bound.get() != selection.shader) {
			++counts.changed;
			return false;
		}
		if (++counts.bound == 1)
			logger::info("[PBR material VS] first physical shader match");
		return ConfiguredMode() == Mode::Apply && bool(identityBuffer);
	}

	inline void Bind(ID3D11DeviceContext* context)
	{
		auto* buffer = identityBuffer.get();
		context->VSSetConstantBuffers(slot, 1, &buffer);
		if (++counts.applied == 1)
			logger::info("[PBR material VS] first native material VS upload omitted");
	}
}
