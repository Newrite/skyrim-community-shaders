#include "StackObserver.h"

#include <Windows.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <cwchar>
#include <mutex>

namespace FramePipeline::Transport::StackObserver
{
	namespace
	{
		constexpr unsigned kEntryBytes = 16;

		struct Hop
		{
			const void* entry{};
			std::array<unsigned char, kEntryBytes> bytes{};
			const void* indirect{};
			bool operator==(const Hop&) const noexcept = default;
		};

		struct Entry
		{
			std::array<Hop, 6> hops{};
			bool operator==(const Entry&) const noexcept = default;
		};

		struct WaterProof
		{
			Entry route;
			Entry hook;
			Hop trampoline;
			const void* relayAllocation{};
			bool operator==(const WaterProof&) const noexcept = default;
		};

		struct Anchor
		{
			ID3D11Device* device{};
			ID3D11DeviceContext* context{};
			const void* const* deviceTable{};
			const void* const* contextTable{};
			const void* const* waterTable{};
			HMODULE system{};
			HMODULE owner{};
			Entry factory;
			std::array<Entry, kDeviceSlots.size()> deviceEntries;
			std::array<Entry, kContextSlots.size()> contextEntries;
			std::array<WaterProof, kWaterSlots.size()> waterEntries;
			std::array<bool, kWaterSlots.size()> waterBefore{};
			std::array<bool, kWaterSlots.size()> waterAfter{};
		};

		Report report;
		Anchor anchor;
		std::mutex metadata;
		std::atomic<bool> enabled{};
		std::atomic<unsigned> observed{};
		std::atomic<unsigned> sampled{};

		constexpr unsigned Index(Stage stage) noexcept { return static_cast<unsigned>(stage); }

		bool Readable(const void* ptr, std::size_t length, HMODULE module = nullptr, bool executable = false) noexcept
		{
			MEMORY_BASIC_INFORMATION memory{};
			if (!ptr || !VirtualQuery(ptr, &memory, sizeof(memory)) || memory.State != MEM_COMMIT ||
			    (memory.Protect & PAGE_GUARD) ||
			    (module && (memory.AllocationBase != module || memory.Type != MEM_IMAGE)))
				return false;
			const auto protect = memory.Protect & 0xFF;
			const auto address = reinterpret_cast<std::uintptr_t>(ptr);
			const auto offset = address - reinterpret_cast<std::uintptr_t>(memory.BaseAddress);
			const auto code = protect == PAGE_EXECUTE_READ;
			const auto readable = code || protect == PAGE_READONLY || protect == PAGE_READWRITE || protect == PAGE_WRITECOPY;
			return readable && (!executable || code) && offset <= memory.RegionSize && length <= memory.RegionSize - offset;
		}

		HMODULE SystemD3D11(const void* factory) noexcept
		{
			HMODULE module{};
			if (!factory || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
				    GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(factory), &module))
				return nullptr;
			wchar_t expected[MAX_PATH]{};
			wchar_t actual[MAX_PATH]{};
			const auto directorySize = GetSystemDirectoryW(expected, MAX_PATH);
			const auto actualSize = GetModuleFileNameW(module, actual, MAX_PATH);
			if (!directorySize || directorySize >= MAX_PATH - 12 || !actualSize || actualSize >= MAX_PATH)
				return nullptr;
			wcscat_s(expected, L"\\d3d11.dll");
			return _wcsicmp(actual, expected) == 0 ? module : nullptr;
		}

		const void* PrivateCode(const void* entry) noexcept
		{
			MEMORY_BASIC_INFORMATION memory{};
			if (!Readable(entry, kEntryBytes, nullptr, true) ||
			    !VirtualQuery(entry, &memory, sizeof(memory)) || memory.Type != MEM_PRIVATE)
				return nullptr;
			return memory.AllocationBase;
		}

		bool Fingerprint(const void* entry, HMODULE owner, Entry& result,
			const void* hook = nullptr, const void* relay = nullptr) noexcept
		{
			bool reachedRelay = false;
			for (auto& hop : result.hops) {
				if (hook && entry == hook)
					return reachedRelay;
				const bool inRelay = relay && relay == PrivateCode(entry);
				if (!inRelay && (!owner || !Readable(entry, hop.bytes.size(), owner, true)))
					return false;
				reachedRelay |= inRelay;
				hop.entry = entry;
				std::memcpy(hop.bytes.data(), entry, hop.bytes.size());
				const auto& bytes = hop.bytes;
				const auto relativeTarget = [&](unsigned size, std::int32_t displacement) {
					return reinterpret_cast<const void*>(reinterpret_cast<std::uintptr_t>(entry) + size + displacement);
				};
				if (bytes[0] == 0xE9 || (bytes[0] == 0xFF && bytes[1] == 0x25)) {
					const bool indirect = bytes[0] == 0xFF;
					std::int32_t displacement{};
					std::memcpy(&displacement, bytes.data() + (indirect ? 2 : 1), sizeof(displacement));
					entry = relativeTarget(indirect ? 6 : 5, displacement);
					if (indirect) {
						if (!Readable(entry, sizeof(entry), inRelay ? nullptr : owner))
							return false;
						if (inRelay) {
							MEMORY_BASIC_INFORMATION cell{};
							if (!VirtualQuery(entry, &cell, sizeof(cell)) || cell.AllocationBase != relay)
								return false;
						}
						hop.indirect = entry;
						std::memcpy(&entry, hop.indirect, sizeof(entry));
					}
				} else if (bytes[0] == 0xEB) {
					entry = relativeTarget(2, static_cast<std::int8_t>(bytes[1]));
				} else if (bytes[0] == 0x48 && bytes[1] == 0xB8 && bytes[10] == 0xFF && bytes[11] == 0xE0) {
					std::memcpy(&entry, bytes.data() + 2, sizeof(entry));
				} else {
					return !hook;
				}
			}
			return false;
		}

		bool SameEntry(const Entry& proof, const void* current, HMODULE owner) noexcept
		{
			Entry fingerprint;
			return proof.hops[0].entry == current && Fingerprint(current, owner, fingerprint) && fingerprint == proof;
		}

		const void* const* Table(const void* object, unsigned lastSlot) noexcept
		{
			const void* const* table{};
			if (!Readable(object, sizeof(table)))
				return nullptr;
			std::memcpy(&table, object, sizeof(table));
			return Readable(table, sizeof(void*) * (lastSlot + 1)) ? table : nullptr;
		}

		bool ReadWater(const void* method, const Entry& native, const Wrapper& wrapper, WaterProof& proof) noexcept
		{
			if (!Fingerprint(wrapper.hook, anchor.owner, proof.hook))
				return false;
			if (method == wrapper.hook)
				return SameEntry(native, wrapper.predecessor, anchor.system);
			// The existing CS installer attests the before/after pair. Independently
			// verify a native entry into the relay allocation and the exact CS thunk.
			proof.relayAllocation = PrivateCode(wrapper.predecessor);
			if (method != native.hops[0].entry || !proof.relayAllocation ||
			    !Fingerprint(method, anchor.system, proof.route, wrapper.hook, proof.relayAllocation))
				return false;
			proof.trampoline.entry = wrapper.predecessor;
			std::memcpy(proof.trampoline.bytes.data(), wrapper.predecessor, proof.trampoline.bytes.size());
			return true;
		}

		void Finish(Stage stage, Finding finding, unsigned slot = 0, std::int32_t result = kUnknownResult,
			unsigned waterInlineMask = 0) noexcept
		{
			report.stages[Index(stage)] = { finding, slot, result, waterInlineMask };
			if (finding == Finding::SampledNative || finding == Finding::SampledWater)
				sampled.fetch_or(1u << Index(stage), std::memory_order_release);
			observed.fetch_or(1u << Index(stage), std::memory_order_release);
		}

		bool IsSampled(Stage stage, Finding finding) noexcept
		{
			return report.stages[Index(stage)].finding == finding;
		}

		Row Sample(Stage stage, ID3D11Device* device, ID3D11DeviceContext* context, std::span<const Wrapper> wrappers,
			std::int32_t providerResult) noexcept
		{
			const bool water = stage != Stage::Provider;
			if (stage == Stage::Evaluate && providerResult != 0)
				return { Finding::ProviderResult, 0, providerResult };
			if (!SameEntry(anchor.factory, anchor.factory.hops[0].entry, anchor.system))
				return { Finding::FactoryEndpoint };
			const auto deviceTable = Table(device, kDeviceSlots.back());
			const auto contextTable = Table(context, kContextSlots.back());
			if (device != anchor.device || context != anchor.context || !deviceTable || !contextTable ||
			    deviceTable != anchor.deviceTable ||
			    (stage == Stage::Provider && contextTable != anchor.contextTable) ||
			    (stage > Stage::Renderer && contextTable != anchor.waterTable))
				return { Finding::Object };
			for (std::size_t i = 0; i < kDeviceSlots.size(); ++i) {
				const auto slot = kDeviceSlots[i];
				if (!SameEntry(anchor.deviceEntries[i], deviceTable[slot], anchor.system))
					return { Finding::DeviceEndpoint, slot };
			}
			if (water && wrappers.size() != kWaterSlots.size())
				return { Finding::WaterChain };
			unsigned inlineMask = 0;
			for (std::size_t i = 0; i < kContextSlots.size(); ++i) {
				const auto slot = kContextSlots[i];
				std::size_t index = 0;
				while (index < kWaterSlots.size() && kWaterSlots[index] != slot)
					++index;
				if (!water || index == kWaterSlots.size()) {
					if (!SameEntry(anchor.contextEntries[i], contextTable[slot], anchor.system))
						return { Finding::ContextEndpoint, slot };
					continue;
				}
				WaterProof proof;
				if (!anchor.waterAfter[index] || wrappers[index].slot != slot ||
				    !ReadWater(contextTable[slot], anchor.contextEntries[i], wrappers[index], proof) ||
				    proof != anchor.waterEntries[index])
					return { Finding::WaterChain, slot };
				if (proof.relayAllocation)
					inlineMask |= 1u << index;
			}
			if (stage == Stage::Renderer)
				anchor.waterTable = contextTable;
			return { water ? Finding::SampledWater : Finding::SampledNative, 0, providerResult, inlineMask };
		}
	}

	void Configure(bool watch) noexcept
	{
		enabled.store(watch, std::memory_order_release);
	}

	bool Enabled() noexcept { return enabled.load(std::memory_order_acquire); }

	bool Needs(Stage stage) noexcept
	{
		const auto index = Index(stage);
		if (!Enabled() || index >= kStageCount)
			return false;
		const auto mask = observed.load(std::memory_order_acquire);
		unsigned required = 0;
		if (stage >= Stage::Provider)
			required |= 1u << Index(Stage::Factory);
		if (stage >= Stage::Renderer)
			required |= 1u << Index(Stage::Provider);
		if (stage >= Stage::Utility)
			required |= 1u << Index(Stage::Renderer);
		return !(mask & (1u << index)) && (sampled.load(std::memory_order_acquire) & required) == required;
	}

	void Factory(const void* factory, ID3D11Device* device, ID3D11DeviceContext* context, Profile profile) noexcept
	{
		if (!enabled.load(std::memory_order_acquire))
			return;
		const std::scoped_lock lock(metadata);
		if (!Needs(Stage::Factory)) {
			// A second successful call invalidates cross-stage pointer identity.
			Finish(Stage::Factory, Finding::Object);
			Configure(false);
			return;
		}
		if (!profile.Candidate()) {
			Finish(Stage::Factory, Finding::Profile);
			return;
		}
		MEMORY_BASIC_INFORMATION self{};
		VirtualQuery(reinterpret_cast<const void*>(&Factory), &self, sizeof(self));
		anchor.system = SystemD3D11(factory);
		anchor.owner = static_cast<HMODULE>(self.AllocationBase);
		anchor.device = device;
		anchor.context = context;
		anchor.deviceTable = Table(device, kDeviceSlots.back());
		anchor.contextTable = Table(context, kContextSlots.back());
		if (!anchor.system || factory != reinterpret_cast<const void*>(
			    GetProcAddress(anchor.system, "D3D11CreateDeviceAndSwapChain")) ||
		    !Fingerprint(factory, anchor.system, anchor.factory))
			return Finish(Stage::Factory, Finding::FactoryEndpoint);
		if (!anchor.deviceTable || !anchor.contextTable)
			return Finish(Stage::Factory, Finding::Object);
		for (std::size_t i = 0; i < kDeviceSlots.size(); ++i) {
			const auto slot = kDeviceSlots[i];
			if (!Fingerprint(anchor.deviceTable[slot], anchor.system, anchor.deviceEntries[i]))
				return Finish(Stage::Factory, Finding::DeviceEndpoint, slot);
		}
		for (std::size_t i = 0; i < kContextSlots.size(); ++i) {
			const auto slot = kContextSlots[i];
			if (!Fingerprint(anchor.contextTable[slot], anchor.system, anchor.contextEntries[i]))
				return Finish(Stage::Factory, Finding::ContextEndpoint, slot);
		}
		Finish(Stage::Factory, Finding::SampledNative);
	}

	void BeforeWaterHook(ID3D11DeviceContext* context, unsigned slot) noexcept
	{
		if (!Needs(Stage::Renderer))
			return;
		const std::scoped_lock lock(metadata);
		if (context != anchor.context || !Needs(Stage::Renderer))
			return;
		const auto water = std::find(kWaterSlots.begin(), kWaterSlots.end(), slot);
		const auto found = std::find(kContextSlots.begin(), kContextSlots.end(), slot);
		const auto table = Table(context, kContextSlots.back());
		if (water != kWaterSlots.end() && found != kContextSlots.end() && table)
			anchor.waterBefore[static_cast<std::size_t>(water - kWaterSlots.begin())] = SameEntry(
				anchor.contextEntries[static_cast<std::size_t>(found - kContextSlots.begin())], table[slot], anchor.system);
	}

	void AfterWaterHook(ID3D11DeviceContext* context, Wrapper wrapper) noexcept
	{
		if (!Needs(Stage::Renderer))
			return;
		const std::scoped_lock lock(metadata);
		if (context != anchor.context || !Needs(Stage::Renderer))
			return;
		const auto water = std::find(kWaterSlots.begin(), kWaterSlots.end(), wrapper.slot);
		const auto found = std::find(kContextSlots.begin(), kContextSlots.end(), wrapper.slot);
		const auto table = Table(context, kContextSlots.back());
		if (water == kWaterSlots.end() || found == kContextSlots.end() || !table)
			return;
		const auto index = static_cast<std::size_t>(water - kWaterSlots.begin());
		anchor.waterEntries[index] = {};
		anchor.waterAfter[index] = anchor.waterBefore[index] && ReadWater(table[wrapper.slot],
			anchor.contextEntries[static_cast<std::size_t>(found - kContextSlots.begin())], wrapper, anchor.waterEntries[index]);
		anchor.waterBefore[index] = false;
	}

	void Observe(Stage stage, ID3D11Device* device, ID3D11DeviceContext* context, Profile profile,
		std::span<const Wrapper> waters, std::int32_t providerResult) noexcept
	{
		if (stage == Stage::Factory || !Needs(stage))
			return;
		const std::scoped_lock lock(metadata);
		if (!Needs(stage) || !IsSampled(Stage::Factory, Finding::SampledNative) ||
		    (stage != Stage::Provider && !IsSampled(Stage::Provider, Finding::SampledNative)) ||
		    (stage >= Stage::Utility && !IsSampled(Stage::Renderer, Finding::SampledWater)))
			return;
		if (!profile.Candidate())
			return Finish(stage, Finding::Profile);
		const auto row = Sample(stage, device, context, waters, providerResult);
		Finish(stage, row.finding, row.slot, row.providerResult, row.waterInlineMask);
	}

	Report Read() noexcept
	{
		const std::scoped_lock lock(metadata);
		return report;
	}
}
