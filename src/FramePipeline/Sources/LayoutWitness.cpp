#include "LayoutWitness.h"

#include "LayoutPolicy.h"
#include "LayoutStub.h"
#include "StaticSources.h"
#include "UtilityQueryObserver.h"

#include <array>
#include <atomic>
#include <mutex>

namespace FramePipeline::Sources
{
	namespace
	{
		using Create = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_INPUT_ELEMENT_DESC*, UINT,
			const void*, SIZE_T, ID3D11InputLayout**);
		using Layout::Verdict;

		// Native stub only reads this gate. Publication is device last via
		// InterlockedExchangePointer. Original and proof are then read-only.
		struct Gate
		{
			PVOID volatile device{};
			Create original{};
			volatile LONG tickets{};
		};
		static_assert(offsetof(Gate, device) == 0 && offsetof(Gate, original) == 8 && offsetof(Gate, tickets) == 16);
		static_assert(LayoutReserve() >= 8 + Layout::Leaf.size());

		struct Tag
		{
			std::uint64_t magic{};
			std::uint64_t device{};
			Verdict verdict{};
			std::uint32_t reserved{};
		};
		static_assert(sizeof(Tag) == 24);
		enum class TagState { absent, own, foreign };

		constexpr GUID tagGuid{ 0x73C3BF12, 0xB405, 0x4AF7, { 0xB4, 0x42, 0xE2, 0xE7, 0xD4, 0x85, 0x4F, 0x65 } };
		constexpr std::uint64_t tagMagic = 0x31534F5041495346;
		constexpr LONG ticketLimit = 4096;
		constexpr std::uintptr_t Builder = 0xD70F90;
		constexpr std::size_t BuilderBytes = 1305;
		constexpr std::uint64_t BuilderHash = 0x78DFBA7721FC2C07;

		Gate gate;
		std::mutex lifecycle;
		bool revoked{};
		std::atomic_bool installed{}, active{};
		std::atomic<const char*> status{ "off" };
		std::atomic_uint inspected{}, supported{}, unsupported{}, conflicts{}, foreignTags{}, writeErrors{};
		std::uintptr_t image{};
		std::array<std::uint8_t, Layout::Stock.size()> installedCall;
		std::array<std::byte, 16> entryPrefix;
		ID3D11Multithread* nativeLock{};

		std::uint64_t HashBuilder() noexcept
		{
			const auto* code = reinterpret_cast<const std::uint8_t*>(image + Builder);
			std::uint64_t hash = 0xCBF29CE484222325;
			for (std::size_t i = 0; i != BuilderBytes; ++i)
				hash = (hash ^ code[i]) * 0x100000001B3;
			return hash;
		}

		bool CallIntact() noexcept
		{
			return installed.load(std::memory_order_acquire) && REL::verify_code(image + Layout::CallSite, installedCall);
		}

		bool MethodIntact() noexcept
		{
			const auto* method = reinterpret_cast<const void*>(gate.original);
			return method && std::memcmp(method, entryPrefix.data(), entryPrefix.size()) == 0;
		}

		LONG Tickets() noexcept { return ::InterlockedCompareExchange(&gate.tickets, 0, 0); }

		bool TakeTicket() noexcept
		{
			for (LONG available = Tickets(); available > 0; available = Tickets())
				if (::InterlockedCompareExchange(&gate.tickets, available - 1, available) == available)
					return true;
			return false;
		}

		std::uint64_t DeviceTag() noexcept
		{
			return reinterpret_cast<std::uintptr_t>(::InterlockedCompareExchangePointer(&gate.device, nullptr, nullptr));
		}

		TagState ReadTag(ID3D11InputLayout* layout, Tag& value) noexcept
		{
			// A foreign GUID collision might be SetPrivateDataInterface, for
			// which retrieving the interface would acquire a COM reference.
			UINT bytes{};
			const auto size = layout->GetPrivateData(tagGuid, &bytes, nullptr);
			if (size == DXGI_ERROR_NOT_FOUND)
				return TagState::absent;
			if ((size != S_OK && size != DXGI_ERROR_MORE_DATA) || bytes != sizeof(Tag) ||
				layout->GetPrivateData(tagGuid, &bytes, &value) != S_OK || bytes != sizeof(Tag) ||
				value.magic != tagMagic || value.device != DeviceTag() || value.reserved ||
				(value.verdict != Verdict::unsupported && value.verdict != Verdict::positionFloat4 &&
					value.verdict != Verdict::conflict))
				return TagState::foreign;
			return TagState::own;
		}

		Verdict Inspect(const D3D11_INPUT_ELEMENT_DESC* input, UINT count) noexcept
		{
			static_assert(DXGI_FORMAT_R32G32B32A32_FLOAT == 2 && D3D11_INPUT_PER_VERTEX_DATA == 0);
			std::array<Layout::Element, D3D11_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT> elements;
			if (!input || !count || count > elements.size())
				return Verdict::unsupported;
			for (UINT i = 0; i != count; ++i) {
				const auto& e = input[i];
				elements[i] = { e.SemanticName ? std::string_view{ e.SemanticName } : std::string_view{},
					e.SemanticIndex, static_cast<std::uint32_t>(e.Format), e.InputSlot, e.AlignedByteOffset,
					static_cast<std::uint32_t>(e.InputSlotClass), e.InstanceDataStepRate };
			}
			return Layout::Classify(std::span(elements).first(count));
		}

		void RecordTag(ID3D11InputLayout* layout, Verdict observed) noexcept
		{
			nativeLock->Enter();
			const auto leave = SKSE::stl::scope_exit([]() noexcept { nativeLock->Leave(); });
			if (!active.load(std::memory_order_acquire) || !CallIntact() || !MethodIntact())
				return;
			Microsoft::WRL::ComPtr<ID3D11Device> owner;
			layout->GetDevice(owner.GetAddressOf());
			if (reinterpret_cast<std::uintptr_t>(owner.Get()) != DeviceTag())
				return;

			Tag existing{};
			const auto state = ReadTag(layout, existing);
			if (state == TagState::foreign) {
				foreignTags.fetch_add(1, std::memory_order_relaxed);
				return;
			}
			const auto merged = state == TagState::own ? Layout::Merge(existing.verdict, observed) : observed;
			if (state == TagState::own && merged == existing.verdict)
				return;
			const Tag tag{ tagMagic, DeviceTag(), merged, 0 };
			if (layout->SetPrivateData(tagGuid, static_cast<UINT>(sizeof(tag)), &tag) == S_OK) {
				if (merged == Verdict::conflict)
					conflicts.fetch_add(1, std::memory_order_relaxed);
				return;
			}
			writeErrors.fetch_add(1, std::memory_order_relaxed);
			if (merged == Verdict::conflict)
				Detail::RevokeLayoutWitness();
		}

		HRESULT STDMETHODCALLTYPE Observe(ID3D11Device* device, const D3D11_INPUT_ELEMENT_DESC* elements,
			UINT count, const void* shader, SIZE_T shaderBytes, ID3D11InputLayout** result) noexcept
		{
			const bool observe = active.load(std::memory_order_acquire) &&
				reinterpret_cast<std::uintptr_t>(_ReturnAddress()) == image + Layout::CallReturn && TakeTicket();
			const auto hr = gate.original(device, elements, count, shader, shaderBytes, result);
			if (observe && hr == S_OK && result && *result && CallIntact() && MethodIntact()) {
				const auto verdict = Inspect(elements, count);
				inspected.fetch_add(1, std::memory_order_relaxed);
				(verdict == Verdict::positionFloat4 ? supported : unsupported).fetch_add(1, std::memory_order_relaxed);
				RecordTag(*result, verdict);
			}
			return hr;
		}
	}

	namespace Detail
	{
		bool InstallLayoutWitness() noexcept
		{
			const auto& module = REL::Module::get();
			image = module.base();
			const auto start = image + Builder;
			const auto& text = module.segment(REL::Segment::textx);
			if (start < text.address() || BuilderBytes > text.size() ||
				start - text.address() > text.size() - BuilderBytes || HashBuilder() != BuilderHash ||
				!REL::verify_code(image + Layout::CallSite, Layout::Stock)) {
				status.store("native-call");
				return false;
			}

			auto& trampoline = SKSE::GetTrampoline();
			if (trampoline.free_size() < LayoutReserve()) {
				status.store("trampoline-full");
				return false;
			}
			auto* cell = static_cast<std::uint8_t*>(trampoline.allocate(LayoutReserve()));
			auto* leaf = cell + sizeof(std::uintptr_t);
			const auto leafAddress = reinterpret_cast<std::uintptr_t>(leaf);
			DWORD64 unwindBase{};
			if (::RtlLookupFunctionEntry(leafAddress, &unwindBase, nullptr) ||
				!Layout::MakeCall(image + Layout::CallSite, reinterpret_cast<std::uintptr_t>(cell), installedCall)) {
				status.store("trampoline-shape");
				return false;
			}
			const auto leafCode = Layout::MakeLeaf(reinterpret_cast<std::uintptr_t>(&gate),
				reinterpret_cast<std::uintptr_t>(&Observe));
			std::memcpy(cell, &leafAddress, sizeof(leafAddress));
			std::memcpy(leaf, leafCode.data(), leafCode.size());
			if (!::FlushInstructionCache(::GetCurrentProcess(), cell, LayoutReserve()) ||
				!REL::safe_write(image + Layout::CallSite, installedCall.data(), installedCall.size(),
					Layout::Stock.data(), Layout::Stock.size())) {
				status.store("patch-refused");
				return false;
			}
			::FlushInstructionCache(::GetCurrentProcess(), reinterpret_cast<const void*>(image + Layout::CallSite), installedCall.size());
			installed.store(true, std::memory_order_release);
			status.store("waiting-device-endpoint");
			return true;
		}

		void StageLayoutWitness(ID3D11Device* device, ID3D11Multithread* protection, void* nativeCreate) noexcept
		{
			std::scoped_lock lock(lifecycle);
			if (revoked || DeviceTag() || !device || !protection || !nativeCreate || !CallIntact())
				return;
			nativeLock = protection;
			gate.original = reinterpret_cast<Create>(nativeCreate);
			std::memcpy(entryPrefix.data(), nativeCreate, entryPrefix.size());
			active.store(true, std::memory_order_release);
			::InterlockedExchange(&gate.tickets, ticketLimit);
			::InterlockedExchangePointer(&gate.device, device);
			status.store("active");
		}

		void RevokeLayoutWitness() noexcept
		{
			std::scoped_lock lock(lifecycle);
			revoked = true;
			active.store(false, std::memory_order_release);
			::InterlockedExchange(&gate.tickets, 0);
			if (installed.load(std::memory_order_relaxed))
				status.store("revoked");
		}
	}

	bool LayoutMatches(ID3D11InputLayout* layout, const UtilityQueryObserver::DrawGuard& guard) noexcept
	{
		if (!layout || !guard.Safe() || !active.load(std::memory_order_acquire) || !CallIntact() || !MethodIntact())
			return false;
		Tag tag{};
		return ReadTag(layout, tag) == TagState::own && tag.verdict == Verdict::positionFloat4;
	}

	LayoutReport ReadLayout() noexcept
	{
		return { status.load(), inspected.load(), supported.load(), unsupported.load(), conflicts.load(),
			foreignTags.load(), writeErrors.load(), static_cast<std::uint32_t>(Tickets()) };
	}
}
