#include "WriterShadow.h"

#include "StaticSources.h"
#include "LayoutWitness.h"
#include "UtilityFrame.h"
#include "UtilityWorldCapture.h"

#include <d3d11_4.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>

namespace FramePipeline::Sources
{
	namespace
	{
		constexpr std::size_t SlotCount = 149;
		constexpr std::size_t DeviceCreateBuffer = 3;
		std::array<void*, WriterSlots.size()> saved;
		Microsoft::WRL::ComPtr<ID3D11Device> device;
		Microsoft::WRL::ComPtr<ID3D11DeviceContext> contextOwner;
		Microsoft::WRL::ComPtr<ID3D11Multithread> nativeLock;
		void** deviceTable{};
		void* createBuffer{};
		std::array<std::byte, 16> createPrefix;
		std::atomic<ID3D11DeviceContext*> staged{};
		std::atomic<void**> published{};

		void** Table(const void* instance) noexcept { return *reinterpret_cast<void** const*>(instance); }

		template <unsigned Slot>
		constexpr std::size_t Index() noexcept
		{
			constexpr auto found = std::ranges::find(WriterSlots, Slot);
			static_assert(found != WriterSlots.end());
			return static_cast<std::size_t>(found - WriterSlots.begin());
		}

		// Invalidation comes before queuing the write. Under Utility's native
		// multithread protection the actual submission is serialized with the
		// draw guard. If a writer invalidates while the draw holds that guard,
		// its GPU mutation still cannot overtake the guarded submission.
		template <unsigned Slot, class Context, class... Arg>
		void Forward(Context* context, ID3D11Resource* destination, Arg... args) noexcept
		{
			const auto stableContext = staged.load(std::memory_order_acquire);
			const bool owned = stableContext && static_cast<ID3D11DeviceContext*>(context) == stableContext;
			const bool receipt = owned && UtilityFrame::BeginExternalWrite(destination);
			UtilityWorldCapture::WriteNotice world(owned ? destination : nullptr, UtilityWorldCapture::WriteOrigin::Command);
			if (published.load(std::memory_order_acquire)) {
				if (owned)
					ObserveMapWrite(destination);
				else
					RevokeDevice();
			}
			using Function = void(STDMETHODCALLTYPE*)(Context*, Arg...);
			reinterpret_cast<Function>(saved[Index<Slot>()])(context, args...);
			if (receipt)
				UtilityFrame::EndExternalWrite();
		}

		void STDMETHODCALLTYPE CopyRegion(ID3D11DeviceContext* context, ID3D11Resource* dst, UINT sub,
			UINT x, UINT y, UINT z, ID3D11Resource* src, UINT srcSub, const D3D11_BOX* box) noexcept
		{
			Forward<46>(context, dst, dst, sub, x, y, z, src, srcSub, box);
		}

		void STDMETHODCALLTYPE Copy(ID3D11DeviceContext* context, ID3D11Resource* dst, ID3D11Resource* src) noexcept
		{
			Forward<47>(context, dst, dst, src);
		}

		void STDMETHODCALLTYPE Update(ID3D11DeviceContext* context, ID3D11Resource* dst, UINT sub,
			const D3D11_BOX* box, const void* src, UINT rowPitch, UINT depthPitch) noexcept
		{
			Forward<48>(context, dst, dst, sub, box, src, rowPitch, depthPitch);
		}

		void STDMETHODCALLTYPE CopyCount(ID3D11DeviceContext* context, ID3D11Buffer* dst, UINT byteOffset,
			ID3D11UnorderedAccessView* src) noexcept
		{
			Forward<49>(context, dst, dst, byteOffset, src);
		}

		void STDMETHODCALLTYPE Resolve(ID3D11DeviceContext* context, ID3D11Resource* dst, UINT sub,
			ID3D11Resource* src, UINT srcSub, DXGI_FORMAT format) noexcept
		{
			Forward<57>(context, dst, dst, sub, src, srcSub, format);
		}

		void STDMETHODCALLTYPE CopyRegion1(ID3D11DeviceContext1* context, ID3D11Resource* dst, UINT sub,
			UINT x, UINT y, UINT z, ID3D11Resource* src, UINT srcSub, const D3D11_BOX* box, UINT flags) noexcept
		{
			Forward<115>(context, dst, dst, sub, x, y, z, src, srcSub, box, flags);
		}

		void STDMETHODCALLTYPE Update1(ID3D11DeviceContext1* context, ID3D11Resource* dst, UINT sub,
			const D3D11_BOX* box, const void* src, UINT rowPitch, UINT depthPitch, UINT flags) noexcept
		{
			Forward<116>(context, dst, dst, sub, box, src, rowPitch, depthPitch, flags);
		}

		void STDMETHODCALLTYPE Discard(ID3D11DeviceContext1* context, ID3D11Resource* dst) noexcept
		{
			Forward<117>(context, dst, dst);
		}

		void STDMETHODCALLTYPE CopyTiles(ID3D11DeviceContext2* context, ID3D11Resource* tiled,
			const D3D11_TILED_RESOURCE_COORDINATE* coordinates, const D3D11_TILE_REGION_SIZE* region,
			ID3D11Buffer* linear, UINT64 offset, UINT flags) noexcept
		{
			// A plain DEFAULT buffer can be the linear destination. Retire
			// it conservatively even if the operation selected the other direction.
			Forward<136>(context, linear, tiled, coordinates, region, linear, offset, flags);
		}

		bool DeviceCreationIntact() noexcept
		{
			return device && Table(device.Get()) == deviceTable &&
				deviceTable[DeviceCreateBuffer] == createBuffer &&
				std::memcmp(createBuffer, createPrefix.data(), createPrefix.size()) == 0;
		}

		bool MatchesWriters(void** table) noexcept
		{
			for (const auto slot : WriterSlots)
				if (table[slot] != WriterHook(slot))
					return false;
			return true;
		}
	}

	void* WriterHook(unsigned slot) noexcept
	{
		switch (slot) {
		case 46: return reinterpret_cast<void*>(&CopyRegion);
		case 47: return reinterpret_cast<void*>(&Copy);
		case 48: return reinterpret_cast<void*>(&Update);
		case 49: return reinterpret_cast<void*>(&CopyCount);
		case 57: return reinterpret_cast<void*>(&Resolve);
		case 115: return reinterpret_cast<void*>(&CopyRegion1);
		case 116: return reinterpret_cast<void*>(&Update1);
		case 117: return reinterpret_cast<void*>(&Discard);
		case 136: return reinterpret_cast<void*>(&CopyTiles);
		default: return nullptr;
		}
	}

	bool StageWriterShadow(ID3D11Device* activeDevice, ID3D11DeviceContext* context, ID3D11Multithread* protection,
		std::span<void* const> original, std::span<void*> shadow, bool nativeLayoutEndpoint) noexcept
	{
		if (!Requested())
			return false;
		if (!activeDevice || !context || !protection || !protection->GetMultithreadProtected() ||
			staged.load(std::memory_order_acquire) || original.size() != SlotCount || shadow.size() != SlotCount) {
			Detail::NoteWriterFailure("writer-stage-input");
			return false;
		}
		for (const auto slot : WriterSlots)
			if (!original[slot] || original[slot] != shadow[slot]) {
				Detail::NoteWriterFailure("writer-stage-slot");
				return false;
			}
		deviceTable = Table(activeDevice);
		createBuffer = deviceTable[DeviceCreateBuffer];
		if (!createBuffer) {
			Detail::NoteWriterFailure("writer-stage-create-buffer");
			return false;
		}
		std::memcpy(createPrefix.data(), createBuffer, createPrefix.size());
		device = activeDevice;
		contextOwner = context;
		nativeLock = protection;
		if (nativeLayoutEndpoint)
			Detail::StageLayoutWitness(activeDevice, protection, deviceTable[11]);
		for (std::size_t i = 0; i != WriterSlots.size(); ++i) {
			const auto slot = WriterSlots[i];
			saved[i] = original[slot];
			shadow[slot] = WriterHook(slot);
		}
		staged.store(context, std::memory_order_release);
		return true;
	}

	bool WriterShadowPublished(ID3D11DeviceContext* context) noexcept
	{
		if (!context || staged.load(std::memory_order_acquire) != context) {
			Detail::NoteWriterFailure("writer-publish-context");
			return false;
		}
		if (!DeviceCreationIntact()) {
			Detail::NoteWriterFailure("writer-create-buffer-changed");
			return false;
		}
		if (!nativeLock->GetMultithreadProtected()) {
			Detail::NoteWriterFailure("writer-publish-protection");
			return false;
		}
		if (!MatchesWriters(Table(context))) {
			Detail::NoteWriterFailure("writer-publish-slots");
			return false;
		}
		void** expected{};
		if (!published.compare_exchange_strong(expected, Table(context), std::memory_order_release)) {
			Detail::NoteWriterFailure("writer-publish-existing");
			return false;
		}
		return Detail::ActivateSources();
	}

	bool WriterShadowIntact(ID3D11DeviceContext* context) noexcept
	{
		const auto table = published.load(std::memory_order_acquire);
		return table && context && context == staged.load(std::memory_order_acquire) &&
			Table(context) == table && MatchesWriters(table) && DeviceCreationIntact();
	}

	namespace Detail
	{
		bool ActiveContextIntact() noexcept { return WriterShadowIntact(staged.load(std::memory_order_acquire)); }

		ID3D11Device* CreationDevice() noexcept
		{
			return ActiveContextIntact() && nativeLock->GetMultithreadProtected() ? device.Get() : nullptr;
		}
	}
}
