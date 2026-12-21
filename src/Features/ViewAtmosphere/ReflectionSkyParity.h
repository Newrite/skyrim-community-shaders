#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>

namespace ReflectionSkyParity
{
	inline constexpr float kPoison = -65504.f;
	inline constexpr UINT kWaitFrames = 30;
	inline constexpr UINT kMaxWaitFrames = 120;
	inline constexpr UINT kSamples = 3;

	struct Result
	{
		UINT checked{}, different{}, invalid{}, skySignal{}, first{ UINT32_MAX };
	};

	struct Extent
	{
		UINT width{}, height{}, depth{}, wordBytes{};
	};

	// Compare raw typed-store words. Compare no padding and reject unwritten sentinels.
	inline bool Compare(const Extent& extent, const D3D11_MAPPED_SUBRESOURCE& stock,
		const D3D11_MAPPED_SUBRESOURCE& split, Result& result) noexcept
	{
		const UINT rowBytes = extent.width * 4 * extent.wordBytes;
		const auto valid = [&](const D3D11_MAPPED_SUBRESOURCE& map) {
			return map.pData && map.RowPitch >= rowBytes &&
			       (extent.depth == 1 || map.DepthPitch >= map.RowPitch * extent.height);
		};
		if (!valid(stock) || !valid(split))
			return false;

		const uint32_t exp = extent.wordBytes == 4 ? 0x7f800000u : 0x7c00u;
		const uint32_t poison = extent.wordBytes == 4 ? std::bit_cast<uint32_t>(kPoison) : 0xfbffu;
		for (UINT z = 0; z < extent.depth; ++z) {
			for (UINT y = 0; y < extent.height; ++y) {
				const auto* a = static_cast<const std::byte*>(stock.pData) + z * stock.DepthPitch + y * stock.RowPitch;
				const auto* b = static_cast<const std::byte*>(split.pData) + z * split.DepthPitch + y * split.RowPitch;
				for (UINT x = 0; x < rowBytes; x += extent.wordBytes) {
					uint32_t expected{}, candidate{};
					if (extent.wordBytes == 4) {
						std::memcpy(&expected, a + x, sizeof(expected));
						std::memcpy(&candidate, b + x, sizeof(candidate));
					} else {
						uint16_t ea{}, eb{};
						std::memcpy(&ea, a + x, sizeof(ea));
						std::memcpy(&eb, b + x, sizeof(eb));
						expected = ea;
						candidate = eb;
					}
					const bool different = expected != candidate;
					const bool invalid = candidate == poison || (expected & exp) == exp || (candidate & exp) == exp;
					if ((different || invalid) && result.first == UINT32_MAX)
						result.first = result.checked;
					result.checked++;
					result.different += different;
					result.invalid += invalid;
					if (extent.wordBytes == 4 && y == 0 && z == 0 && (expected & 0x7fffffffu))
						++result.skySignal;
				}
			}
		}
		return true;
	}

	struct Pair
	{
		winrt::com_ptr<ID3D11Resource> privateOutput;
		std::array<winrt::com_ptr<ID3D11Resource>, 2> staging;
		winrt::com_ptr<ID3D11UnorderedAccessView> write;
		winrt::com_ptr<ID3D11ShaderResourceView> view;
		Extent extent;

		bool Allocate(ID3D11Device* device, ID3D11Texture2D* original)
		{
			D3D11_TEXTURE2D_DESC desc{};
			original->GetDesc(&desc);
			extent = { desc.Width, desc.Height, 1, 4 };
			if (desc.Width != 3 || desc.Height != 2 || desc.Format != DXGI_FORMAT_R32G32B32A32_FLOAT ||
			    desc.MipLevels != 1 || desc.ArraySize != 1 || desc.SampleDesc.Count != 1 || desc.SampleDesc.Quality != 0 ||
			    desc.Usage != D3D11_USAGE_DEFAULT || desc.MiscFlags != 0)
				return false;
			desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
			winrt::com_ptr<ID3D11Texture2D> texture;
			if (FAILED(device->CreateTexture2D(&desc, nullptr, texture.put())))
				return false;
			privateOutput.copy_from(texture.get());
			if (FAILED(device->CreateUnorderedAccessView(texture.get(), nullptr, write.put())) ||
			    FAILED(device->CreateShaderResourceView(texture.get(), nullptr, view.put())))
				return false;
			desc.BindFlags = 0;
			desc.Usage = D3D11_USAGE_STAGING;
			desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			for (auto& copy : staging) {
				texture = nullptr;
				if (FAILED(device->CreateTexture2D(&desc, nullptr, texture.put())))
					return false;
				copy.copy_from(texture.get());
			}
			return true;
		}

		bool Allocate(ID3D11Device* device, ID3D11Texture3D* original)
		{
			D3D11_TEXTURE3D_DESC desc{};
			original->GetDesc(&desc);
			extent = { desc.Width, desc.Height, desc.Depth, 2 };
			if (desc.Width != 32 || desc.Height != 32 || desc.Depth != 32 || desc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT ||
			    desc.MipLevels != 1 || desc.Usage != D3D11_USAGE_DEFAULT || desc.MiscFlags != 0)
				return false;
			desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
			winrt::com_ptr<ID3D11Texture3D> texture;
			if (FAILED(device->CreateTexture3D(&desc, nullptr, texture.put())))
				return false;
			privateOutput.copy_from(texture.get());
			if (FAILED(device->CreateUnorderedAccessView(texture.get(), nullptr, write.put())))
				return false;
			desc.BindFlags = 0;
			desc.Usage = D3D11_USAGE_STAGING;
			desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			for (auto& copy : staging) {
				texture = nullptr;
				if (FAILED(device->CreateTexture3D(&desc, nullptr, texture.put())))
					return false;
				copy.copy_from(texture.get());
			}
			return true;
		}

		void Copy(ID3D11DeviceContext* context, ID3D11Resource* stock)
		{
			context->CopyResource(staging[0].get(), stock);
			context->CopyResource(staging[1].get(), privateOutput.get());
		}

		HRESULT Read(ID3D11DeviceContext* context, Result& result)
		{
			std::array<D3D11_MAPPED_SUBRESOURCE, 2> map{};
			const HRESULT stock = context->Map(staging[0].get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &map[0]);
			if (stock != S_OK)
				return stock;
			HRESULT split = context->Map(staging[1].get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &map[1]);
			if (split == S_OK) {
				if (!Compare(extent, map[0], map[1], result))
					split = E_FAIL;
				context->Unmap(staging[1].get(), 0);
			}
			context->Unmap(staging[0].get(), 0);
			return split;
		}
	};

	struct Inputs
	{
		static constexpr UINT kSrvCount = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;
		std::array<winrt::com_ptr<ID3D11ShaderResourceView>, kSrvCount> srvs;
		std::array<winrt::com_ptr<ID3D11Buffer>, 3> cb;
		winrt::com_ptr<ID3D11SamplerState> sampler;

		explicit Inputs(ID3D11DeviceContext* context)
		{
			std::array<ID3D11ShaderResourceView*, kSrvCount> raw{};
			context->CSGetShaderResources(0, kSrvCount, raw.data());
			for (UINT i = 0; i < kSrvCount; ++i)
				srvs[i].attach(raw[i]);
			context->CSGetConstantBuffers(5, 1, cb[0].put());
			context->CSGetConstantBuffers(6, 1, cb[1].put());
			context->CSGetConstantBuffers(12, 1, cb[2].put());
			context->CSGetSamplers(0, 1, sampler.put());
		}

		bool Same(ID3D11DeviceContext* context, ID3D11ShaderResourceView* t70, ID3D11ShaderResourceView* t77) const
		{
			const Inputs current(context);
			for (UINT i = 0; i < kSrvCount; ++i) {
				const auto* expected = i == 70 ? t70 : i == 77 ? t77 : srvs[i].get();
				if (current.srvs[i].get() != expected)
					return false;
			}
			return SameConstants(current);
		}

		bool SameSkyInputs(const Inputs& afterMedium) const
		{
			// Stock binds SH and history only after its sky dispatch. Sky does not read previous medium.
			for (UINT i = 0; i < kSrvCount; ++i) {
				if (i != 70 && i != 77 && i != 125 && i != 126 && srvs[i].get() != afterMedium.srvs[i].get())
					return false;
			}
			return !srvs[70] && !srvs[77] && SameConstants(afterMedium);
		}

		bool SameConstants(const Inputs& other) const
		{
			return other.cb[0].get() == cb[0].get() && other.cb[1].get() == cb[1].get() &&
			       other.cb[2].get() == cb[2].get() && other.sampler.get() == sampler.get();
		}
	};

	class Trial
	{
	public:
		struct Source
		{
			ID3D11Texture2D* sky;
			ID3D11ShaderResourceView* stockSky;
			ID3D11Texture3D* luminance;
			ID3D11Texture3D* transmittance;
			ID3D11ShaderResourceView* historyLum;
			ID3D11ShaderResourceView* historyTr;
			ID3D11UnorderedAccessView* partsWrite;
			ID3D11ShaderResourceView* partsRead;
			ID3D11ComputeShader* partsShader;
			ID3D11ComputeShader* finishShader;
			ID3D11ComputeShader* mediumShader;
		};

		bool WantsStockWitness(UINT frame) const noexcept
		{
			return started && !closed && !pending && age(frame, last) >= kWaitFrames;
		}

		static bool StockReady(ID3D11DeviceContext* context, ID3D11ComputeShader* shader,
			ID3D11UnorderedAccessView* u0, ID3D11UnorderedAccessView* u1 = nullptr)
		{
			return context && context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE && Outputs(context, shader, u0, u1);
		}

		void Step(ID3D11DeviceContext* context, UINT frame, UINT flags, bool historyValid, bool clouds,
			const Source& source, bool medium, const Inputs* stockSky)
		{
			if (closed)
				return;
			if (!context || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE || (owner && owner.get() != context)) {
				Close("context");
				return;
			}
			if (!started) {
				first = last = frame;
				started = true;
				owner.copy_from(context);
				logger::info("ReflectionSkyParity armed frame={} medium={} maxPairs={}", frame, medium, kSamples);
			}
			if (pending) {
				if (age(frame, queued) > kMaxWaitFrames) {
					Close("readback_timeout");
					return;
				}
				if (frame != queued && frame != polled) {
					polled = frame;
					Poll(context, medium);
				}
			}
			if (closed || pending || age(frame, last) < kWaitFrames)
				return;
			if (age(frame, first) > kWaitFrames * (kSamples + 1) + kMaxWaitFrames) {
				Close("capture_timeout");
				return;
			}
			if (!stockSky || !Unpredicated(context))
				return;
			if (!event && !Allocate(context, source, medium)) {
				Close("resources");
				return;
			}
			if (!Dispatch(context, source, medium, *stockSky)) {
				Close("bindings");
				return;
			}
			queued = last = frame;
			pairFlags = flags;
			pairHistory = historyValid;
			pairClouds = clouds;
			pending = true;
			++submitted;
			context->End(event.get());
			logger::info("ReflectionSkyParity queued pair={} frame={} flags={:#x} history={} clouds={} medium={}",
				submitted, queued, pairFlags, pairHistory, pairClouds, medium);
		}

		void Invalidate()
		{
			if (started && !closed)
				Close("shader_cache_invalidated");
		}

	private:
		static UINT age(UINT current, UINT previous) noexcept { return current - previous; }

		static bool Unpredicated(ID3D11DeviceContext* context)
		{
			winrt::com_ptr<ID3D11Predicate> predicate;
			context->GetPredication(predicate.put(), nullptr);
			return !predicate;
		}

		static bool Outputs(ID3D11DeviceContext* context, ID3D11ComputeShader* shader,
			ID3D11UnorderedAccessView* u0 = nullptr, ID3D11UnorderedAccessView* u1 = nullptr)
		{
			std::array<ID3D11ClassInstance*, D3D11_SHADER_MAX_INTERFACES> interfaces{};
			UINT count = static_cast<UINT>(interfaces.size());
			winrt::com_ptr<ID3D11ComputeShader> actualShader;
			context->CSGetShader(actualShader.put(), interfaces.data(), &count);
			for (auto* instance : interfaces)
				if (instance)
					instance->Release();
			std::array<ID3D11UnorderedAccessView*, 2> views{};
			context->CSGetUnorderedAccessViews(0, 2, views.data());
			const bool matched = actualShader.get() == shader && count == 0 && views[0] == u0 && views[1] == u1;
			for (auto* view : views)
				if (view)
					view->Release();
			return matched && Unpredicated(context);
		}

		bool Allocate(ID3D11DeviceContext* context, const Source& source, bool medium)
		{
			winrt::com_ptr<ID3D11Device> device;
			context->GetDevice(device.put());
			if (!device || !sky.Allocate(device.get(), source.sky))
				return false;
			if (medium && (!luminance.Allocate(device.get(), source.luminance) ||
			               !transmittance.Allocate(device.get(), source.transmittance)))
				return false;

			const D3D11_QUERY_DESC query{ D3D11_QUERY_EVENT, 0 };
			return SUCCEEDED(device->CreateQuery(&query, event.put()));
		}

		bool Dispatch(ID3D11DeviceContext* context, const Source& source, bool medium, const Inputs& stockSky)
		{
			if (!Outputs(context, source.mediumShader))
				return false;
			const Inputs inputs(context);
			if (inputs.srvs[70].get() != source.stockSky || inputs.srvs[77].get() != source.stockSky ||
			    inputs.srvs[125].get() != source.historyLum || inputs.srvs[126].get() != source.historyTr ||
			    !inputs.srvs[127] || !inputs.sampler || !inputs.cb[0] || !inputs.cb[1] || !inputs.cb[2] ||
			    !stockSky.SameSkyInputs(inputs))
				return false;

			const auto srv = [&](UINT slot, ID3D11ShaderResourceView* resource) {
				context->CSSetShaderResources(slot, 1, &resource);
			};
			const auto uav = [&](ID3D11UnorderedAccessView* u0, ID3D11UnorderedAccessView* u1) {
				ID3D11UnorderedAccessView* views[]{ u0, u1 };
				context->CSSetUnorderedAccessViews(0, 2, views, nullptr);
			};
			const auto run = [&](ID3D11ComputeShader* shader, ID3D11UnorderedAccessView* u0, ID3D11UnorderedAccessView* u1,
			                     ID3D11ShaderResourceView* t70, ID3D11ShaderResourceView* t77, UINT x, UINT y) {
				srv(70, t70);
				srv(77, t77);
				uav(u0, u1);
				context->CSSetShader(shader, nullptr, 0);
				const bool valid = Outputs(context, shader, u0, u1) && inputs.Same(context, t70, t77);
				if (valid)
					context->Dispatch(x, y, 1);
				uav(nullptr, nullptr);
				return valid;
			};
			constexpr float poison[4]{ kPoison, kPoison, kPoison, kPoison };
			// The production split is disabled in this mode. Its existing scratch stays private.
			context->ClearUnorderedAccessViewFloat(source.partsWrite, poison);
			context->ClearUnorderedAccessViewFloat(sky.write.get(), poison);
			bool valid = run(source.partsShader, source.partsWrite, nullptr, nullptr, nullptr, 8, 1) &&
			             run(source.finishShader, sky.write.get(), nullptr, nullptr, source.partsRead, 1, 1);
			if (valid && medium) {
				context->ClearUnorderedAccessViewFloat(luminance.write.get(), poison);
				context->ClearUnorderedAccessViewFloat(transmittance.write.get(), poison);
				valid = run(source.mediumShader, luminance.write.get(), transmittance.write.get(),
					sky.view.get(), sky.view.get(), 16, 32);
			}

			srv(70, source.stockSky);
			srv(77, source.stockSky);
			context->CSSetShader(source.mediumShader, nullptr, 0);
			if (!Outputs(context, source.mediumShader) || !inputs.Same(context, source.stockSky, source.stockSky))
				return false;
			if (!valid)
				return false;

			// The originals are read-only here. Leave the stock bindings in place for host cleanup.
			sky.Copy(context, source.sky);
			if (medium) {
				luminance.Copy(context, source.luminance);
				transmittance.Copy(context, source.transmittance);
			}
			return true;
		}

		void Poll(ID3D11DeviceContext* context, bool medium)
		{
			BOOL ready{};
			const HRESULT status = context->GetData(event.get(), &ready, sizeof(ready), D3D11_ASYNC_GETDATA_DONOTFLUSH);
			if (status == S_FALSE || (status == S_OK && !ready))
				return;
			if (status != S_OK) {
				Close("event");
				return;
			}
			Result sh, lum, tr;
			HRESULT mapped = sky.Read(context, sh);
			if (mapped == S_OK && medium)
				mapped = luminance.Read(context, lum);
			if (mapped == S_OK && medium)
				mapped = transmittance.Read(context, tr);
			if (mapped == DXGI_ERROR_WAS_STILL_DRAWING)
				return;
			if (mapped != S_OK) {
				Close("map");
				return;
			}
			pending = false;
			const bool pass = sh.checked == 24 && (!medium || (lum.checked == 131072 && tr.checked == 131072)) &&
			                  !(sh.different || sh.invalid || lum.different || lum.invalid || tr.different || tr.invalid);
			logger::info("ReflectionSkyParity result pair={} frame={} flags={:#x} history={} clouds={} pass={} "
			             "skyWords={} skyDiff={} skyInvalid={} skyFirst={} skyNonzeroCoeff={} "
			             "lumWords={} lumDiff={} lumInvalid={} lumFirst={} trWords={} trDiff={} trInvalid={} trFirst={}",
				submitted, queued, pairFlags, pairHistory, pairClouds, pass, sh.checked, sh.different, sh.invalid, sh.first, sh.skySignal,
				lum.checked, lum.different, lum.invalid, lum.first, tr.checked, tr.different, tr.invalid, tr.first);
			if (!pass) {
				Close("comparison_failed");
				return;
			}
			++passed;
			if (passed == kSamples)
				Close("complete");
		}

		void Close(const char* reason)
		{
			closed = true;
			pending = false;
			event = nullptr;
			sky = {};
			luminance = {};
			transmittance = {};
			owner = nullptr;
			logger::info("ReflectionSkyParity stopped reason={} submitted={} passed={}", reason, submitted, passed);
		}

		winrt::com_ptr<ID3D11DeviceContext> owner;
		winrt::com_ptr<ID3D11Query> event;
		Pair sky, luminance, transmittance;
		UINT first{}, last{}, queued{}, polled{}, submitted{}, passed{}, pairFlags{};
		bool started{}, pending{}, closed{}, pairHistory{}, pairClouds{};
	};
}
