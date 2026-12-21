#include "MaterialProbe.h"
#include "MaterialSequence.h"

#include "FramePipeline/Materials/GpuTable.h"
#include "Globals.h"
#include "State.h"
#include "UtilityFrame.h"
#include "UtilityQueryObserver.h"

#include <atomic>
#include <cstring>
#include <filesystem>

namespace FramePipeline::Lighting::MaterialProbe
{
	namespace
	{
		using Microsoft::WRL::ComPtr;
		constexpr auto kObserve = LR"(Data/SKSE/Plugins/CommunityShaders/RigidLightingMaterials.observe)";
		constexpr auto kUpload = LR"(Data/SKSE/Plugins/CommunityShaders/RigidLightingMaterialsUpload.enable)";
		constexpr std::uintptr_t kPsMapReturn = 0x12F20C5;
		constexpr unsigned kMaxSamples = 32;
		constexpr unsigned kMaterialSlot = 1;
		constexpr unsigned kStateForbidden = (0x3fu << 24) | (1u << 3) | (1u << 15) | (1u << 18) |
			(1u << 20) | (1u << 23);

		enum class Mode { Off, Observe, Upload };
		enum class Work { Idle, Copy, Uploaded, Failed };

		struct Counters
		{
			std::atomic_uint64_t writerMaps{}, paired{}, sampled{}, limited{}, stageMiss{}, windowMiss{}, writerMiss{};
			std::atomic_uint64_t immutablePair{}, copyIssued{}, captured{}, uploaded{}, repeat{}, denied{};
		} counts;

		struct Local
		{
			Sequence writer;
			ComPtr<ID3D11DeviceContext1> context;
			ComPtr<ID3D11Device> device;
			ComPtr<ID3D11Query> event;
			std::array<ComPtr<ID3D11Buffer>, kMaxPixelBytes / 16> stages;
			Materials::GpuTable table;
			Materials::Descriptor pending;
			std::uint64_t frame{}, scene{}, epoch{}, serial{}, serviced{};
			std::uintptr_t image{};
			Work work{ Work::Idle };
			unsigned samples{}, sourceBytes{};
			bool active{};
		};
		thread_local std::unique_ptr<Local> local;

		Mode Selected() noexcept
		{
			static const auto mode = []() noexcept {
				try {
					std::error_code ec;
					if (std::filesystem::exists(kUpload, ec) && !ec)
						return Mode::Upload;
					if (std::filesystem::exists(kObserve, ec) && !ec)
						return Mode::Observe;
				} catch (...) {
				}
				return Mode::Off;
			}();
			return mode;
		}

		const RE::BSGraphics::PixelShader* NativePS() noexcept
		{
			const auto* const state = globals::state;
			return state && state->currentShader && state->currentShader->shaderType == RE::BSShader::Type::Lighting &&
			       !(state->currentPixelDescriptor & kStateForbidden) && globals::game::currentPixelShader ?
				*globals::game::currentPixelShader : nullptr;
		}

		bool Immutable2D(ID3D11ShaderResourceView* input) noexcept
		{
			if (!input)
				return false;
			D3D11_SHADER_RESOURCE_VIEW_DESC view{};
			input->GetDesc(&view);
			if (view.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D)
				return false;
			ComPtr<ID3D11Resource> resource;
			input->GetResource(resource.GetAddressOf());
			ComPtr<ID3D11Texture2D> texture;
			if (!resource || FAILED(resource.As(&texture)))
				return false;
			D3D11_TEXTURE2D_DESC desc{};
			texture->GetDesc(&desc);
			return desc.Usage == D3D11_USAGE_IMMUTABLE && !desc.MiscFlags &&
			       desc.BindFlags == D3D11_BIND_SHADER_RESOURCE && desc.SampleDesc.Count == 1;
		}

		// Record exactly the ordinary base PS b1 window for the captured writer.
		ComPtr<ID3D11Buffer> Bound(Local& owner, const RE::BSGraphics::PixelShader& shader,
			unsigned& bytes) noexcept
		{
			ComPtr<ID3D11Buffer> bound;
			UINT first{}, count{};
			owner.context->PSGetConstantBuffers1(kMaterialSlot, 1, bound.GetAddressOf(), &first, &count);
			const auto& group = shader.constantBuffers[kMaterialSlot];
			if (!bound || bound.Get() != REX::W32::AsReal(group.buffer) || first || !count ||
			    count > D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT)
				return {};
			D3D11_BUFFER_DESC desc{};
			bound->GetDesc(&desc);
			bytes = desc.ByteWidth;
			if (desc.Usage != D3D11_USAGE_DYNAMIC || desc.BindFlags != D3D11_BIND_CONSTANT_BUFFER ||
			    !bytes || bytes > kMaxPixelBytes || bytes % 16 || bytes / 16 > count)
				return {};
			return bound;
		}

		struct Scope
		{
			const UtilityQueryObserver::DrawGuard& guard;
			ID3D11DeviceContext* context;
			static bool Current(void* value) noexcept
			{
				const auto& self = *static_cast<const Scope*>(value);
				return self.guard.AtlasReady() && UtilityFrame::Stable(self.context);
			}
		};

		bool Fail(Local& owner) noexcept
		{
			owner.work = Work::Failed;
			counts.denied.fetch_add(1, std::memory_order_relaxed);
			return false;
		}

		bool Poll(Local& owner, Scope& scope) noexcept
		{
			if (owner.work == Work::Idle)
				return true;
			if (owner.work == Work::Failed || !Scope::Current(&scope))
				return false;
			BOOL ready = FALSE;
			const auto hr = owner.context->GetData(owner.event.Get(), &ready, sizeof(ready), D3D11_ASYNC_GETDATA_DONOTFLUSH);
			if (hr == S_FALSE || (hr == S_OK && !ready))
				return false;
			if (hr != S_OK)
				return Fail(owner);
			if (owner.work == Work::Uploaded) {
				if (!owner.table.Reclaim(owner.serial))
					return Fail(owner);
				owner.work = Work::Idle;
				return true;
			}
			auto* const staging = owner.stages[owner.sourceBytes / 16 - 1].Get();
			D3D11_MAPPED_SUBRESOURCE read{};
			const auto mapped = owner.context->Map(staging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &read);
			if (mapped == DXGI_ERROR_WAS_STILL_DRAWING)
				return false;
			if (mapped != S_OK)
				return Fail(owner);
			if (read.pData)
				std::memcpy(owner.pending.constants.ps.data(), read.pData, owner.sourceBytes);
			owner.context->Unmap(staging, 0);
			if (!read.pData || !Scope::Current(&scope))
				return Fail(owner);
			counts.captured.fetch_add(1, std::memory_order_relaxed);
			for (unsigned i = 0; i < owner.sourceBytes / 4; ++i)
				owner.pending.pixelConstants[i / 32] |= 1u << (i % 32);
			if (!owner.serial && !owner.table.Initialize(owner.device.Get(), owner.context.Get(), owner.epoch, { 64, 1, 1 }))
				return Fail(owner);
			if (owner.serial == UINT64_MAX || !owner.table.BeginFrame(owner.frame))
				return Fail(owner);
			const auto serial = ++owner.serial;
			if (!owner.table.Intern(owner.pending, serial))
				return Fail(owner);
			const auto changed = owner.table.Publish(serial, { Scope::Current, &scope });
			if (changed.authorityLost || !Scope::Current(&scope))
				return Fail(owner);
			if (changed.rows)
				counts.uploaded.fetch_add(changed.rows, std::memory_order_relaxed);
			else
				counts.repeat.fetch_add(1, std::memory_order_relaxed);
			owner.context->End(owner.event.Get());
			owner.work = Work::Uploaded;
			return false;
		}

		void Copy(Local& owner, const Draw& draw, const RE::BSGraphics::PixelShader& native,
			ID3D11Buffer* expectedResource, unsigned bytes) noexcept
		{
			if (owner.serviced == owner.frame || owner.work == Work::Failed)
				return;
			owner.serviced = owner.frame;
			UtilityQueryObserver::DrawGuard guard(owner.context.Get());
			Scope scope{ guard, owner.context.Get() };
			if (!Scope::Current(&scope)) {
				counts.denied.fetch_add(1, std::memory_order_relaxed);
				return;
			}
			if (!Poll(owner, scope))
				return;
			UINT size{};
			auto resource = Bound(owner, native, size);
			if (resource.Get() != expectedResource || size != bytes || NativePS() != &native) {
				counts.denied.fetch_add(1, std::memory_order_relaxed);
				return;
			}
			if (!owner.event) {
				const D3D11_QUERY_DESC query{ D3D11_QUERY_EVENT, 0 };
				if (FAILED(owner.device->CreateQuery(&query, owner.event.GetAddressOf()))) {
					(void)Fail(owner);
					return;
				}
			}
			auto& staging = owner.stages[bytes / 16 - 1];
			if (!staging) {
				D3D11_BUFFER_DESC desc{};
				desc.ByteWidth = bytes;
				desc.Usage = D3D11_USAGE_STAGING;
				desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
				if (FAILED(owner.device->CreateBuffer(&desc, nullptr, staging.GetAddressOf()))) {
					(void)Fail(owner);
					return;
				}
			}
			if (!Scope::Current(&scope)) {
				(void)Fail(owner);
				return;
			}
			owner.pending = {};
			owner.pending.device = owner.epoch;
			owner.pending.bindingGeneration = owner.scene;
			owner.pending.shaderGeneration = owner.scene;
			owner.pending.vs = draw.vsId;
			owner.pending.ps = draw.psId;
			owner.pending.layout = 1;  // Private PS byte-image diagnostic. No replay layout registration.
			owner.pending.technique = draw.technique;
			owner.pending.rawTechnique = draw.rawTechnique;
			owner.sourceBytes = bytes;
			owner.context->CopyResource(staging.Get(), resource.Get());
			if (!Scope::Current(&scope)) {
				(void)Fail(owner);
				return;
			}
			owner.context->End(owner.event.Get());
			owner.work = Work::Copy;
			counts.copyIssued.fetch_add(1, std::memory_order_relaxed);
		}
	}

	bool Requested() noexcept { return Selected() != Mode::Off; }

	Status Read() noexcept
	{
		const auto mode = Selected();
		return { mode == Mode::Upload ? "private-copy" : (mode == Mode::Observe ? "observe-writer" : "off"),
			counts.writerMaps.load(), counts.paired.load(), counts.sampled.load(), counts.limited.load(),
			counts.stageMiss.load(), counts.windowMiss.load(), counts.writerMiss.load(), counts.immutablePair.load(),
			counts.copyIssued.load(), counts.captured.load(), counts.uploaded.load(), counts.repeat.load(), counts.denied.load() };
	}

	void BeginWorld(std::uint64_t frame, std::uint64_t scene, std::uint64_t epoch,
		ID3D11DeviceContext* context, std::uintptr_t image) noexcept
	{
		if (!Requested() || !context || !frame || !scene || !epoch || !image)
			return;
		if (!REL::verify_code(image + kPsMapReturn - 3, REL::make_pattern<"FF 50 70">()))
			return;
		if (local && (local->epoch != epoch || local->scene != scene ||
		              static_cast<ID3D11DeviceContext*>(local->context.Get()) != context))
			local.reset();
		if (!local) {
			try {
				auto next = std::make_unique<Local>();
				if (FAILED(context->QueryInterface(IID_PPV_ARGS(next->context.GetAddressOf()))) ||
				    static_cast<ID3D11DeviceContext*>(next->context.Get()) != context)
					return;
				context->GetDevice(next->device.GetAddressOf());
				if (!next->device)
					return;
				next->scene = scene;
				next->epoch = epoch;
				local = std::move(next);
			} catch (...) {
				return;
			}
		}
		local->frame = frame;
		local->image = image;
		local->samples = 0;
		local->writer = {};
		local->active = true;
	}

	void EndWorld() noexcept
	{
		if (local) {
			local->active = false;
			local->writer = {};
		}
	}

	void Reset() noexcept { local.reset(); }

	void Mapped(const void* returnPC, ID3D11DeviceContext* context, ID3D11Resource* resource, unsigned subresource,
		unsigned mapType, unsigned flags, const void* data) noexcept
	{
		if (!local || !local->active)
			return;
		Writer record;
		if (reinterpret_cast<std::uintptr_t>(returnPC) == local->image + kPsMapReturn && !subresource && !flags &&
		    data && mapType == D3D11_MAP_WRITE_DISCARD && context == local->context.Get()) {
			const auto* shader = NativePS();
			if (shader) {
				auto* const buffer = REX::W32::AsReal(shader->constantBuffers[kMaterialSlot].buffer);
				if (buffer && buffer == resource) {
					D3D11_BUFFER_DESC desc{};
					buffer->GetDesc(&desc);
					if (desc.Usage == D3D11_USAGE_DYNAMIC && desc.BindFlags == D3D11_BIND_CONSTANT_BUFFER)
						record = { context, resource, shader, data, desc.ByteWidth };
				}
			}
		}
		local->writer.Map(resource, record);
		if (record)
			counts.writerMaps.fetch_add(1, std::memory_order_relaxed);
	}

	void Unmapping(ID3D11DeviceContext* context, ID3D11Resource* resource, unsigned subresource) noexcept
	{
		if (!local || !local->active)
			return;
		const auto* shader = NativePS();
		const auto* data = shader ? shader->constantBuffers[kMaterialSlot].data : nullptr;
		if (local->writer.Unmap(context, resource, shader, data, subresource))
			counts.paired.fetch_add(1, std::memory_order_relaxed);
	}

	void Observe(const Draw& draw) noexcept
	{
		if (!local || !local->active)
			return;
		auto& owner = *local;
		if (owner.samples == kMaxSamples) {
			counts.limited.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		++owner.samples;
		counts.sampled.fetch_add(1, std::memory_order_relaxed);
		const auto* const vs = globals::game::currentVertexShader ? *globals::game::currentVertexShader : nullptr;
		const auto* const ps = NativePS();
		if (!vs || !ps || !draw.vsId || !draw.psId || REX::W32::AsReal(vs->shader) != draw.vs ||
		    REX::W32::AsReal(ps->shader) != draw.ps) {
			counts.stageMiss.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		UINT bytes{};
		auto resource = Bound(owner, *ps, bytes);
		if (!resource) {
			counts.windowMiss.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		if (!owner.writer.Matches(owner.context.Get(), resource.Get(), ps, bytes)) {
			counts.writerMiss.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		if (Immutable2D(draw.diffuse) && Immutable2D(draw.normal))
			counts.immutablePair.fetch_add(1, std::memory_order_relaxed);
		if (Selected() == Mode::Upload)
			Copy(owner, draw, *ps, resource.Get(), bytes);
	}
}
