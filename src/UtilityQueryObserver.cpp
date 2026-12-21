#include "UtilityQueryObserver.h"
#include "UtilityNativeClone19041.h"

#include "Features/Upscaling.h"
#include "FramePipeline/Sources/StaticSources.h"
#include "FramePipeline/Sources/WriterShadow.h"
#include "Globals.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <utility>

namespace UtilityQueryObserver
{
	namespace
	{
		using Microsoft::WRL::ComPtr;
		namespace Sources = FramePipeline::Sources;
		using QueryCall = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Asynchronous*);
		using ExecuteCall = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11CommandList*, BOOL);

		// Slots and extent from the SDK ID3D11DeviceContext4 C interface.
		constexpr std::size_t kSlots = 149;
		constexpr std::size_t kIndexed = 12;
		constexpr std::size_t kBegin = 27;
		constexpr std::size_t kEnd = 28;
		constexpr std::size_t kExecute = 58;
		constexpr std::size_t kOwnerInput = 18;
		constexpr std::size_t kCreateInputLayout = 11;
		// IA VB setter 18 and ranged VS CB getter 125 are already proven by
		// OwnerInputIntact and the base guard respectively.
		constexpr std::array kReplaySlots{ 7u, 119u };
		constexpr std::size_t kFingerprintBytes = 16;
		constexpr std::array kThreadSlots{ 3u, 4u, 5u, 6u };
		constexpr std::array kDeviceSlots{ 0u, 1u, 2u, 3u, 5u, 7u, 10u, 12u, 24u, 37u, 40u };
		// ID3D11Device C vtable, Windows d3d11 19041.5794.
		constexpr std::array kHiZDeviceSlots{ 8u, 18u };
		constexpr std::uintptr_t kHiZDeviceTable = 0x1D0D68;
		constexpr std::array<std::uintptr_t, 2> kHiZDeviceRvas{ 0xE1290, 0xDEA0 };
		constexpr std::array<std::array<unsigned char, kFingerprintBytes>, 2> kHiZDeviceBytes{ {
			{ 0x48, 0x83, 0xEC, 0x58, 0x4C, 0x8B, 0xD9, 0x4C, 0x8B, 0xD2, 0x33, 0xC9, 0x4D, 0x85, 0xC0, 0x74 },
			{ 0x48, 0x8B, 0xC4, 0x41, 0x54, 0x41, 0x56, 0x41, 0x57, 0x48, 0x81, 0xEC, 0x30, 0x01, 0x00, 0x00 }
		} };
		constexpr std::array kDevice3Slots{ 0u, 1u, 2u, 43u, 50u, 61u };
		// Native calls on the Utility scratch/submit path. Ordinary CS Map
		// and Unmap are not part of this guarded mutation surface.
		constexpr std::array kOwnedSlots{
			0u, 1u, 2u, 3u, 11u, 12u, 25u, 27u, 28u, 29u, 33u, 44u, 47u, 48u, 53u, 58u,
			74u, 76u, 78u, 79u, 80u, 82u, 83u, 84u, 86u, 89u, 90u, 91u, 92u, 93u, 94u, 95u,
			98u, 102u, 106u, 112u, 125u
		};
		constexpr auto kIndexedOwned = static_cast<std::size_t>(
			std::ranges::find(kOwnedSlots, kIndexed) - kOwnedSlots.begin());
		static_assert(kIndexedOwned < kOwnedSlots.size());
		// Additional IA setters, indirect draw, dispatch, and CS state endpoints.
		// Their ownership is optional for the original single-draw Utility trial.
		constexpr std::array kAtlasSlots{
			17u, 19u, 39u, 41u, 67u, 68u, 69u, 71u, 105u, 107u, 124u, 130u
		};

		struct EntryProof
		{
			std::array<const void*, 4> entries{};
			std::array<const void*, 4> indirect{};
			std::array<const void*, 4> targets{};
			std::array<std::array<unsigned char, kFingerprintBytes>, 4> bytes{};
			std::size_t count{};
			bool overlayRelease{};

			bool Stable() const noexcept
			{
				if (!overlayRelease)
					return BytesStable();
				// The external owner can retire its own relay. Lost storage
				// invalidates the contract before any private dispatch.
				__try {
					return BytesStable();
				} __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ||
				           GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
					return false;
				}
			}

			bool BytesStable() const noexcept
			{
				for (std::size_t i = 0; i < count; ++i) {
					if (std::memcmp(entries[i], bytes[i].data(), kFingerprintBytes) != 0)
						return false;
					if (indirect[i] && std::memcmp(indirect[i], &targets[i], sizeof(void*)) != 0)
						return false;
				}
				return count != 0;
			}
		};

		template <std::size_t N>
		struct TableProof
		{
			void** table{};
			std::array<void*, N> methods{};
			std::array<EntryProof, N> fingerprints{};

			bool Stable(const std::array<unsigned, N>& slots) const noexcept
			{
				for (std::size_t i = 0; i < slots.size(); ++i)
					if (table[slots[i]] != methods[i] || !fingerprints[i].Stable())
						return false;
				return true;
			}
		};

		struct Endpoints
		{
			// The immutable PE template is a different dispatch vector from the
			// protected entry points installed inside the live Windows context.
			std::array<void*, kSlots> referenceOriginals{};
			std::array<void*, kSlots> originals{};
			std::array<void*, kSlots + 1> shadow{};
			std::array<void*, 3> wrapped{};
			std::array<void*, kOwnedSlots.size()> ownedExpected{};
			std::array<void*, Sources::WriterSlots.size()> writerExpected{};
			std::array<EntryProof, kOwnedSlots.size()> fingerprints{};
			std::array<EntryProof, kAtlasSlots.size()> atlasFingerprints{};
			std::array<EntryProof, Sources::WriterSlots.size()> writerFingerprints{};
			std::array<std::array<unsigned char, kFingerprintBytes>, Sources::WriterSlots.size()> writerHookBytes{};
			EntryProof ownerInputFingerprint{};
			EntryProof waterQueryFingerprint{};
			std::array<EntryProof, kReplaySlots.size()> replayFingerprints{};
			EntryProof layoutFingerprint{};
			std::array<std::array<unsigned char, kFingerprintBytes>, 3> wrappedFingerprints{};
			std::array<void*, kThreadSlots.size()> threadMethods{};
			std::array<EntryProof, kThreadSlots.size()> threadFingerprints{};
			void* indexedHook{};
			void* layoutEntry{};
			std::array<unsigned char, kFingerprintBytes> indexedHookBytes{};
			EntryProof factoryProof;
			HMODULE module{};
			TableProof<kDeviceSlots.size()> deviceTable;
			TableProof<kDevice3Slots.size()> device3Table;
			void** originalTable{};
			void** threadTable{};
			ID3D11Device* device{};
			bool embeddedContext{};
			bool atlasCaptured{};
			bool ownerInputCaptured{};
			bool layoutCaptured{};
			bool writersStaged{};
			bool queryTemplatesCaptured{};

			void** ShadowTable() noexcept { return shadow.data() + 1; }
		};

		std::mutex metadata;
		Policy policy;
		FactoryWitness factoryWitness;
		HiZDeviceReport hizDeviceReport;
		Endpoints endpoints;
		std::atomic<ID3D11DeviceContext*> installed{};
		std::atomic<WaterQuery> waterQuery{};
		std::atomic<bool> enabled{};
		std::array<ComPtr<IUnknown>, Policy::capacity> retainedQueries;
		bool setupAttempted{};
		thread_local bool insideDraw{};
		thread_local bool insideEndpoint{};
		struct ProfilerTimestamp
		{
			ID3D11Asynchronous* query{};
			bool issued{};
		};
		thread_local ProfilerTimestamp* profilerTimestamp{};

		void Reject(Denial reason) noexcept
		{
			const std::scoped_lock lock(metadata);
			policy.Reject(reason);
		}

		// Avoid caching absence before Developer Tools loads. Check for late
		// module arrival outside the observer's metadata and context locks.
		bool CaptureConflict() noexcept
		{
			if (!GetModuleHandleW(L"renderdoc.dll"))
				return false;
			const std::scoped_lock lock(metadata);
			if (policy.Read().phase == Phase::Requested || policy.Observing())
				policy.Reject(Denial::ConflictingProfile);
			return true;
		}

		Denial UnsupportedRuntime() noexcept
		{
			const auto& upscaling = globals::features::upscaling;
			if (!upscaling.loaded)
				return Denial::Count;
			if (upscaling.d3d12SwapChainActive)
				return Denial::FrameGenProxy;
			if (upscaling.IsBackendInitialized())
				return Denial::StreamlineBackend;
			return upscaling.settings.frameGenerationMode ? Denial::FrameGenSetting : Denial::Count;
		}

		void** Table(const void* object) noexcept
		{
			return *reinterpret_cast<void** const*>(object);
		}

		HMODULE SystemD3D11(const void* factory) noexcept
		{
			HMODULE module{};
			if (!factory || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
			    GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(factory), &module))
				return nullptr;
			wchar_t expected[MAX_PATH]{};
			wchar_t actual[MAX_PATH]{};
			const auto size = GetSystemDirectoryW(expected, MAX_PATH);
			if (!module || !size || size >= MAX_PATH - 12 || !GetModuleFileNameW(module, actual, MAX_PATH))
				return nullptr;
			wcscat_s(expected, L"\\d3d11.dll");
			return _wcsicmp(actual, expected) == 0 ? module : nullptr;
		}

		bool SafeRange(const void* address, std::size_t bytes, HMODULE module, bool executable) noexcept
		{
			MEMORY_BASIC_INFORMATION region{};
			if (!address || !VirtualQuery(address, &region, sizeof(region)) || region.State != MEM_COMMIT ||
			    region.Type != MEM_IMAGE || (region.Protect & (PAGE_GUARD | PAGE_NOACCESS)) ||
			    region.AllocationBase != module)
				return false;
			const auto offset = reinterpret_cast<std::uintptr_t>(address) - reinterpret_cast<std::uintptr_t>(region.BaseAddress);
			const auto protection = region.Protect & 0xFF;
			const bool isExecutable = protection == PAGE_EXECUTE_READ;
			const bool isReadable = isExecutable || protection == PAGE_READONLY;
			return isReadable && (!executable || isExecutable) &&
			       offset <= region.RegionSize && bytes <= region.RegionSize - offset;
		}

		#include "UtilityFactoryClone.inl"

		bool CaptureNativeEntry(const void* method, HMODULE module, EntryProof& proof) noexcept
		{
			// Follow bounded native in-image jump thunks so a later detour
			// at the resolved entry invalidates the same proof.
			for (std::size_t i = 0; i < proof.entries.size(); ++i) {
				if (!SafeRange(method, kFingerprintBytes, module, true))
					return false;
				proof.entries[i] = method;
				proof.count = i + 1;
				std::memcpy(proof.bytes[i].data(), method, kFingerprintBytes);
				const auto* first = static_cast<const unsigned char*>(method);
				const void* target{};
				if (first[0] == 0xE9) {
					std::int32_t displacement{};
					std::memcpy(&displacement, first + 1, sizeof(displacement));
					target = first + 5 + displacement;
				} else if (first[0] == 0xEB) {
					target = first + 2 + static_cast<std::int8_t>(first[1]);
				} else if (first[0] == 0xFF && first[1] == 0x25) {
					std::int32_t displacement{};
					std::memcpy(&displacement, first + 2, sizeof(displacement));
					const auto* address = first + 6 + displacement;
					if (!SafeRange(address, sizeof(target), module, false))
						return false;
					std::memcpy(&target, address, sizeof(target));
					proof.indirect[i] = address;
					proof.targets[i] = target;
				} else if (first[0] == 0x48 && first[1] == 0xB8 && first[10] == 0xFF && first[11] == 0xE0) {
					std::memcpy(&target, first + 2, sizeof(target));
				} else {
					return true;
				}
				method = target;
			}
			return false;
		}

		bool HiZDeviceImage(HMODULE module) noexcept
		{
			using namespace NativeClone19041;
			const auto base = reinterpret_cast<std::uintptr_t>(module);
			const auto* header = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + kNtOffset);
			return SafeRange(header, sizeof(*header), module, false) && header->Signature == IMAGE_NT_SIGNATURE &&
			       header->FileHeader.Machine == IMAGE_FILE_MACHINE_AMD64 && header->FileHeader.TimeDateStamp == kTimestamp &&
			       header->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC &&
			       header->OptionalHeader.SizeOfImage == kImageBytes && header->OptionalHeader.CheckSum == kChecksum &&
			       (header->OptionalHeader.ImageBase == kPreferredBase || header->OptionalHeader.ImageBase == base);
		}

		bool CheckHiZDevice(const Endpoints& proof, const char* stage, std::array<FactoryWitness, 2>& witnesses) noexcept
		{
			const auto module = proof.module;
			const auto base = reinterpret_cast<std::uintptr_t>(module);
			auto** const table = Table(proof.device);
			const auto* expectedTable = reinterpret_cast<void**>(base + kHiZDeviceTable);
			bool ready = true;
			for (std::size_t i = 0; i < kHiZDeviceSlots.size(); ++i) {
				const auto slot = kHiZDeviceSlots[i];
				const auto* expected = reinterpret_cast<const void*>(base + kHiZDeviceRvas[i]);
				const void* observed = nullptr;
				const char* reason = nullptr;
				SpanWitness span;
				if (!ReadImageSpan(table, (slot + 1) * sizeof(void*), module, span))
					reason = "deviceTable";
				else {
					observed = table[slot];
					if (table != expectedTable || observed != expected)
						reason = "slotIdentity";
					else if (!SafeRange(observed, kHiZDeviceBytes[i].size(), module, true) ||
					         std::memcmp(observed, kHiZDeviceBytes[i].data(), kHiZDeviceBytes[i].size()))
						reason = "entryBytes";
				}
				if (reason || witnesses[i].slot == UINT_MAX || std::strcmp(witnesses[i].stage, stage) != 0)
					witnesses[i] = DescribeFactoryEndpoint(stage, reason ? reason : "native", observed ? observed : table,
					                                       module, slot);
				ready &= !reason;
			}
			return ready;
		}

		void CaptureHiZDevice(const Endpoints& proof) noexcept
		{
			HiZDeviceReport report;
			if (REL::Module::get().version() == SKSE::RUNTIME_SSE_1_5_97 && HiZDeviceImage(proof.module)) {
				report.startupCertified = CheckHiZDevice(proof, "factoryReturn", report.methods);
			} else {
				for (std::size_t i = 0; i < kHiZDeviceSlots.size(); ++i)
					report.methods[i] = DescribeFactoryEndpoint("factoryReturn", "unsupportedImage",
					                                           proof.module, proof.module, kHiZDeviceSlots[i]);
			}
			const std::scoped_lock lock(metadata);
			hizDeviceReport = report;
		}

		// In the controlled test profile Steam routes only Device::Release through
		// its overlay. Never call that function directly or change its routing.
		// This compatibility path cannot certify any context, draw or writer slot.
		bool CaptureOverlayRelease(const void* method, HMODULE module, EntryProof& proof) noexcept
		{
			if (method != reinterpret_cast<const unsigned char*>(module) + 0x81300 ||
			    !SafeRange(method, kFingerprintBytes, module, true))
				return false;
			std::error_code error;
			if (!std::filesystem::is_regular_file(
			        "Data/SKSE/Plugins/CommunityShaders/FramePipelineUtilitySteamRelease.enable", error))
				return false;
			const auto overlay = GetModuleHandleW(L"gameoverlayrenderer64.dll");
			if (!overlay)
				return false;
			const auto* image = reinterpret_cast<const unsigned char*>(overlay);
			if (!SafeRange(image, sizeof(IMAGE_DOS_HEADER), overlay, false))
				return false;
			const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
			if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < 0 || dos->e_lfanew > 0x1000)
				return false;
			const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image + dos->e_lfanew);
			if (!SafeRange(nt, sizeof(*nt), overlay, false) || nt->Signature != IMAGE_NT_SIGNATURE ||
			    nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 || nt->FileHeader.TimeDateStamp != 0x6B22BEC9 ||
			    nt->OptionalHeader.SizeOfImage != 0x190000 || nt->OptionalHeader.CheckSum != 0x16907E)
				return false;
			constexpr std::array<unsigned char, 16> callbackBytes{ 0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83,
				0xEC, 0x20, 0x48, 0x8B, 0x05, 0xBF, 0x4C, 0x0F };
			const auto* callback = image + 0x57C80;
			if (!SafeRange(callback, callbackBytes.size(), overlay, true) ||
			    std::memcmp(callback, callbackBytes.data(), callbackBytes.size()) != 0)
				return false;

			EntryProof observed;
			observed.overlayRelease = true;
			const auto* current = static_cast<const unsigned char*>(method);
			for (std::size_t i = 0; i < observed.entries.size(); ++i) {
				if (i && current != callback) {
					MEMORY_BASIC_INFORMATION region{};
					if (!VirtualQuery(current, &region, sizeof(region)) || region.State != MEM_COMMIT ||
					    region.Type != MEM_PRIVATE || (region.Protect != PAGE_EXECUTE_READ && region.Protect != PAGE_EXECUTE_READWRITE) ||
					    region.RegionSize < kFingerprintBytes || reinterpret_cast<std::uintptr_t>(current) -
					        reinterpret_cast<std::uintptr_t>(region.BaseAddress) > region.RegionSize - kFingerprintBytes)
						return false;
				}
				observed.entries[i] = current;
				observed.count = i + 1;
				std::memcpy(observed.bytes[i].data(), current, kFingerprintBytes);
				if (current == callback) {
					if (!observed.Stable())
						return false;
					proof = observed;
					return true;
				}
				std::int32_t displacement{};
				if (current[0] == 0xE9) {
					std::memcpy(&displacement, current + 1, sizeof(displacement));
					current += 5 + displacement;
				} else if (current[0] == 0xFF && current[1] == 0x25) {
					std::memcpy(&displacement, current + 2, sizeof(displacement));
					const auto* slot = current + 6 + displacement;
					MEMORY_BASIC_INFORMATION region{};
					if (!VirtualQuery(slot, &region, sizeof(region)) || region.State != MEM_COMMIT ||
					    (region.Protect & (PAGE_GUARD | PAGE_NOACCESS)) || region.RegionSize < sizeof(current) ||
					    reinterpret_cast<std::uintptr_t>(slot) - reinterpret_cast<std::uintptr_t>(region.BaseAddress) >
					        region.RegionSize - sizeof(current))
						return false;
					observed.indirect[i] = slot;
					std::memcpy(&current, slot, sizeof(current));
					observed.targets[i] = current;
				} else if (current[0] == 0x48 && current[1] == 0xB8 && current[10] == 0xFF && current[11] == 0xE0) {
					std::memcpy(&current, current + 2, sizeof(current));
				} else {
					return false;
				}
			}
			return false;
		}

		bool ObserveRelease(const void* method, HMODULE module, EntryProof& proof) noexcept
		{
			__try {
				return CaptureOverlayRelease(method, module, proof);
			} __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ||
			           GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
				return false;
			}
		}

		template <std::size_t N>
		bool CaptureTable(void** table, HMODULE module, const std::array<unsigned, N>& slots,
		    TableProof<N>& proof, const char* stage) noexcept
		{
			SpanWitness span;
			if (!ReadImageSpan(table, (slots.back() + 1) * sizeof(void*), module, span)) {
				SetFactoryWitness(stage, span.reason, reinterpret_cast<const void*>(reinterpret_cast<std::uintptr_t>(table) +
					span.offset), module, static_cast<unsigned>(span.offset / sizeof(void*)), span.regions, span.offset);
				return false;
			}
			proof.table = table;
			for (std::size_t i = 0; i < slots.size(); ++i) {
				proof.methods[i] = table[slots[i]];
				if (!CaptureNativeEntry(proof.methods[i], module, proof.fingerprints[i])) {
					if (slots[i] == 2 && (std::strcmp(stage, "deviceTable") == 0 || std::strcmp(stage, "device3Table") == 0) &&
					    ObserveRelease(proof.methods[i], module, proof.fingerprints[i]))
						continue;
					SetFactoryWitness(stage, "entryProof", proof.methods[i], module, slots[i]);
					return false;
				}
			}
			return true;
		}

		template <class Alias, class Source>
		bool Aliases(Source* source, const void* expected) noexcept
		{
			ComPtr<Alias> alias;
			return SUCCEEDED(source->QueryInterface(IID_PPV_ARGS(alias.GetAddressOf()))) && alias.Get() == expected;
		}

		bool ContextIdentity(ID3D11DeviceContext* context, const Endpoints& candidate) noexcept
		{
			ComPtr<IUnknown> identity;
			if (FAILED(context->QueryInterface(IID_PPV_ARGS(identity.GetAddressOf()))) || !identity) {
				SetFactoryWitness("contextIdentity", "queryInterface", context, candidate.module);
				return false;
			}
			if (identity.Get() == context)
				return true;
			// The certified Windows 19041.5794 embedded context exposes a controlling
			// IUnknown subobject distinct from the callable context and multithread pointers.
			constexpr std::uintptr_t kControllerOffset = 0xF0;
			constexpr std::uintptr_t kControllerTable = 0x1CFBA0;
			constexpr std::array kControllerSlots{ 0u, 1u, 2u };
			constexpr std::array<std::uintptr_t, 3> kControllerMethods{ 0x34170, 0x47560, 0x46880 };
			const auto address = reinterpret_cast<std::uintptr_t>(context);
			if (!candidate.embeddedContext || address < kControllerOffset ||
			    reinterpret_cast<std::uintptr_t>(identity.Get()) != address - kControllerOffset) {
				SetFactoryWitness("contextIdentity", "foreignController", identity.Get(), candidate.module);
				return false;
			}
			const auto module = reinterpret_cast<std::uintptr_t>(candidate.module);
			auto** table = Table(identity.Get());
			if (reinterpret_cast<std::uintptr_t>(table) != module + kControllerTable) {
				SetFactoryWitness("contextIdentity", "controllerTable", table, candidate.module);
				return false;
			}
			TableProof<kControllerSlots.size()> proof;
			if (!CaptureTable(table, candidate.module, kControllerSlots, proof, "contextIdentityTable"))
				return false;
			for (std::size_t i = 0; i < kControllerMethods.size(); ++i) {
				if (reinterpret_cast<std::uintptr_t>(proof.methods[i]) != module + kControllerMethods[i]) {
					SetFactoryWitness("contextIdentity", "controllerMethod", proof.methods[i], candidate.module,
						static_cast<unsigned>(i));
					return false;
				}
			}
			if (!Aliases<IUnknown>(identity.Get(), identity.Get()) ||
			    !Aliases<ID3D11DeviceChild>(identity.Get(), context) ||
			    !Aliases<ID3D11DeviceContext>(identity.Get(), context) ||
			    !Aliases<ID3D11DeviceContext1>(identity.Get(), context) ||
			    !Aliases<ID3D11DeviceContext2>(identity.Get(), context) ||
			    !Aliases<ID3D11DeviceContext3>(identity.Get(), context) ||
			    !Aliases<ID3D11DeviceContext4>(identity.Get(), context) ||
			    Table(identity.Get()) != table || !proof.Stable(kControllerSlots)) {
				SetFactoryWitness("contextIdentity", "controllerRoundTrip", identity.Get(), candidate.module);
				return false;
			}
			return true;
		}

		bool AllContextAliases(ID3D11Device* device, ID3D11DeviceContext* context, Endpoints& candidate) noexcept
		{
			if (!ContextIdentity(context, candidate) || !Aliases<ID3D11DeviceChild>(context, context) ||
			    !Aliases<ID3D11DeviceContext>(context, context) || !Aliases<ID3D11DeviceContext1>(context, context) ||
			    !Aliases<ID3D11DeviceContext2>(context, context) || !Aliases<ID3D11DeviceContext3>(context, context) ||
			    !Aliases<ID3D11DeviceContext4>(context, context))
				return false;
			ComPtr<ID3D11Device3> modern;
			if (FAILED(device->QueryInterface(IID_PPV_ARGS(modern.GetAddressOf()))) ||
			    !CaptureTable(Table(modern.Get()), candidate.module, kDevice3Slots, candidate.device3Table, "device3Table"))
				return false;
			ComPtr<ID3D11DeviceContext> base;
			ComPtr<ID3D11DeviceContext1> first;
			ComPtr<ID3D11DeviceContext2> second;
			ComPtr<ID3D11DeviceContext3> third;
			device->GetImmediateContext(base.GetAddressOf());
			modern->GetImmediateContext1(first.GetAddressOf());
			modern->GetImmediateContext2(second.GetAddressOf());
			modern->GetImmediateContext3(third.GetAddressOf());
			return base.Get() == context && first.Get() == context && second.Get() == context && third.Get() == context;
		}

		bool EndpointsIntact(ID3D11DeviceContext* context) noexcept
		{
			if (Table(context) != endpoints.ShadowTable() || Table(endpoints.device) != endpoints.deviceTable.table ||
			    !endpoints.deviceTable.Stable(kDeviceSlots) || !endpoints.device3Table.Stable(kDevice3Slots) ||
			    !endpoints.factoryProof.Stable())
				return false;
			const auto water = waterQuery.load(std::memory_order_acquire);
			if (water && (reinterpret_cast<const void*>(water) != endpoints.waterQueryFingerprint.entries[0] ||
			              !endpoints.waterQueryFingerprint.Stable()))
				return false;
			if (endpoints.writersStaged) {
				if (endpoints.layoutCaptured && (endpoints.deviceTable.table[kCreateInputLayout] != endpoints.layoutEntry ||
				    !endpoints.layoutFingerprint.Stable()))
					return false;
				for (std::size_t i = 0; i < Sources::WriterSlots.size(); ++i) {
					const auto slot = Sources::WriterSlots[i];
					const auto hook = endpoints.writerExpected[i];
					if (endpoints.originalTable[slot] != endpoints.referenceOriginals[slot] ||
					    endpoints.ShadowTable()[slot] != hook ||
					    std::memcmp(hook, endpoints.writerHookBytes[i].data(), kFingerprintBytes) != 0 ||
					    !endpoints.writerFingerprints[i].Stable())
						return false;
				}
			}
			const auto* shadow = endpoints.ShadowTable();
			for (std::size_t i = 0; i < kOwnedSlots.size(); ++i) {
				const auto slot = kOwnedSlots[i];
				if (endpoints.originalTable[slot] != endpoints.referenceOriginals[slot] ||
				    shadow[slot] != endpoints.ownedExpected[i] ||
				    !endpoints.fingerprints[i].Stable())
					return false;
			}
			for (std::size_t i = 0; i < endpoints.wrapped.size(); ++i)
				if (std::memcmp(endpoints.wrapped[i], endpoints.wrappedFingerprints[i].data(), kFingerprintBytes) != 0)
					return false;
			if (endpoints.indexedHook &&
			    std::memcmp(endpoints.indexedHook, endpoints.indexedHookBytes.data(), kFingerprintBytes) != 0)
				return false;
			return true;
		}

		bool AtlasIntact() noexcept
		{
			if (!endpoints.atlasCaptured)
				return false;
			const auto shadow = endpoints.ShadowTable();
			for (std::size_t i = 0; i < kAtlasSlots.size(); ++i) {
				const auto slot = kAtlasSlots[i];
				if (shadow[slot] != endpoints.originals[slot] ||
				    endpoints.originalTable[slot] != endpoints.referenceOriginals[slot] ||
				    !endpoints.atlasFingerprints[i].Stable())
					return false;
			}
			return true;
		}

		bool OwnerInputIntact() noexcept
		{
			return endpoints.ownerInputCaptured && endpoints.layoutCaptured &&
			       endpoints.ShadowTable()[kOwnerInput] == endpoints.originals[kOwnerInput] &&
			       endpoints.originalTable[kOwnerInput] == endpoints.referenceOriginals[kOwnerInput] &&
			       endpoints.ownerInputFingerprint.Stable() &&
			       endpoints.deviceTable.table[kCreateInputLayout] == endpoints.layoutEntry &&
			       endpoints.layoutFingerprint.Stable();
		}

		bool ReplayIntact() noexcept
		{
			const auto shadow = endpoints.ShadowTable();
			for (std::size_t i = 0; i < kReplaySlots.size(); ++i) {
				const auto slot = kReplaySlots[i];
				if (shadow[slot] != endpoints.originals[slot] ||
				    endpoints.originalTable[slot] != endpoints.referenceOriginals[slot] ||
				    !endpoints.replayFingerprints[i].Stable())
					return false;
			}
			return true;
		}

		bool LockIntact(ID3D11Multithread* lock) noexcept
		{
			if (!lock)
				return false;
			const auto table = Table(lock);
			if (table != endpoints.threadTable)
				return false;
			for (std::size_t i = 0; i < kThreadSlots.size(); ++i)
				if (table[kThreadSlots[i]] != endpoints.threadMethods[i] ||
				    !endpoints.threadFingerprints[i].Stable())
					return false;
			return true;
		}

		bool GetNativeLock(ID3D11DeviceContext* context, ComPtr<ID3D11Multithread>& lock) noexcept
		{
			return SUCCEEDED(context->QueryInterface(IID_PPV_ARGS(lock.GetAddressOf()))) && LockIntact(lock.Get());
		}

		struct NativeSection
		{
			ComPtr<ID3D11Multithread> lock;
			bool entered{};
			explicit NativeSection(ID3D11DeviceContext* context) noexcept
			{
				if (GetNativeLock(context, lock)) {
					lock->Enter();
					entered = true;
				}
			}
			~NativeSection()
			{
				if (entered)
					lock->Leave();
			}
			bool Protected() const noexcept { return entered && lock->GetMultithreadProtected(); }
		};

		// Native child objects can expose an independently aligned controlling
		// IUnknown. Keep the actual query interface, owner and controlling
		// identity exact. Never infer identity from a fixed allocation delta.
		bool QueryIdentity(ID3D11Query* query, IUnknown* identity) noexcept
		{
			if (!query || !identity)
				return false;
			if (identity == static_cast<IUnknown*>(query))
				return true;
			const auto base = reinterpret_cast<std::uintptr_t>(endpoints.module);
			const auto* const* table = Table(identity);
			if (!endpoints.embeddedContext || reinterpret_cast<std::uintptr_t>(table) != base + 0x1CFBA0 ||
			    !SafeRange(table, 3 * sizeof(void*), endpoints.module, false))
				return false;
			constexpr std::array<std::uintptr_t, 3> methods{ 0x34170, 0x47560, 0x46880 };
			for (std::size_t i = 0; i < methods.size(); ++i) {
				if (reinterpret_cast<std::uintptr_t>(table[i]) != base + methods[i])
					return false;
			}
			return Aliases<ID3D11Query>(identity, query) && Aliases<ID3D11Asynchronous>(identity, query) &&
			       Aliases<IUnknown>(identity, identity);
		}

		struct Query
		{
			ComPtr<IUnknown> identity;
			QueryKind kind{ QueryKind::Unknown };
			const void* immediate{};

			const void* Key() const noexcept { return identity ? identity.Get() : immediate; }
		};

		QueryKind ClassifyKind(D3D11_QUERY type) noexcept
		{
			switch (type) {
			case D3D11_QUERY_EVENT: return QueryKind::Event;
			case D3D11_QUERY_TIMESTAMP: return QueryKind::Instant;
			case D3D11_QUERY_TIMESTAMP_DISJOINT: return QueryKind::Timing;
			default: return QueryKind::Sensitive;
			}
		}

		Query Classify(ID3D11Asynchronous* query) noexcept
		{
			Query result;
			if (!query || !SafeRange(Table(query), 8 * sizeof(void*), endpoints.module, false))
				return result;
			for (const auto slot : { 0u, 1u, 2u, 3u }) {
				EntryProof proof;
				if (!CaptureNativeEntry(Table(query)[slot], endpoints.module, proof))
					return result;
			}
			ComPtr<ID3D11Query> typed;
			ComPtr<ID3D11Device> owner;
			if (FAILED(query->QueryInterface(IID_PPV_ARGS(typed.GetAddressOf()))) || typed.Get() != query ||
			    !SafeRange(Table(typed.Get()), 9 * sizeof(void*), endpoints.module, false))
				return result;
			EntryProof getDesc;
			if (!CaptureNativeEntry(Table(typed.Get())[8], endpoints.module, getDesc))
				return result;
			typed->GetDevice(owner.GetAddressOf());
			if (owner.Get() != endpoints.device || FAILED(typed.As(&result.identity)) || !QueryIdentity(typed.Get(), result.identity.Get())) {
				result.identity.Reset();
				return result;
			}
			D3D11_QUERY_DESC description{};
			typed->GetDesc(&description);
			result.kind = ClassifyKind(description.Query);
			return result;
		}

		#include "UtilityQueryTemplates.inl"

		struct EndpointScope
		{
			bool previous = insideEndpoint;
			EndpointScope() noexcept { insideEndpoint = true; }
			~EndpointScope() { insideEndpoint = previous; }
		};

		template <bool Begin>
		void STDMETHODCALLTYPE QueryHook(ID3D11DeviceContext* context, ID3D11Asynchronous* query) noexcept
		{
			const auto original = reinterpret_cast<QueryCall>(endpoints.originals[Begin ? kBegin : kEnd]);
			EndpointScope endpoint;
			const bool own = context == installed.load(std::memory_order_acquire);
			const auto water = waterQuery.load(std::memory_order_acquire);
			if (water && own)
				water(context, query, Begin);
			if (endpoint.previous || !own) {
				Reject(Denial::Reentrant);
				original(context, query);
				return;
			}
			bool observing{};
			{
				const std::scoped_lock lock(metadata);
				if (policy.Observing() && Table(context) != endpoints.ShadowTable())
					policy.Reject(Denial::LateOwner);
				observing = policy.Observing();
			}
			// Preserve Water and stock forwarding after loss of Utility authority.
			// Do not acquire or call a driver interface just to classify the query.
			if (!observing) {
				original(context, query);
				return;
			}
			if (insideDraw) {
				if constexpr (!Begin) {
					if (profilerTimestamp && profilerTimestamp->query == query) {
						auto& request = *std::exchange(profilerTimestamp, nullptr);
						const auto info = ClassifyForEndpoint(query);
						{
							const std::scoped_lock lock(metadata);
							if (!policy.ProfilerTimestamp(info.Key(), info.kind))
								return;
						}
						original(context, query);
						request.issued = true;
						return;
					}
				}
				// The Oracle owns the native section. End(EVENT) is a native,
				// verified one-shot and is the only allowed in-scope query call.
				const auto info = ClassifyForEndpoint(query);
				{
					const std::scoped_lock lock(metadata);
					policy.InScope(Begin, info.Key(), info.kind);
				}
				original(context, query);
				return;
			}
			NativeSection section(context);
			if (!section.Protected()) {
				Reject(Denial::Protection);
				original(context, query);
				return;
			}
			auto info = ClassifyForEndpoint(query);
			if constexpr (Begin) {
				std::size_t slot;
				{
					const std::scoped_lock lock(metadata);
					slot = policy.Begin(info.Key(), info.kind);
				}
				if (slot != Policy::noSlot)
					retainedQueries[slot] = std::move(info.identity);
			}
			original(context, query);
			if constexpr (!Begin) {
				std::size_t slot;
				{
					const std::scoped_lock lock(metadata);
					slot = policy.End(info.Key(), info.kind);
				}
				if (slot != Policy::noSlot)
					retainedQueries[slot].Reset();
			}
		}

		void STDMETHODCALLTYPE ExecuteHook(ID3D11DeviceContext* context, ID3D11CommandList* list, BOOL restore) noexcept
		{
			Reject(Denial::CommandList);
			Sources::RevokeDevice();
			reinterpret_cast<ExecuteCall>(endpoints.originals[kExecute])(context, list, restore);
		}
	}

	void Configure(bool requested, bool conflictingProfile) noexcept
	{
		if (!requested)
			return;
		const std::scoped_lock lock(metadata);
		policy.Request();
		if (conflictingProfile)
			policy.Reject(Denial::ConflictingProfile);
		enabled.store(true, std::memory_order_release);
	}

	bool Requested() noexcept
	{
		return enabled.load(std::memory_order_acquire);
	}

	bool WaterBridgeRequested() noexcept
	{
		static const bool requested = [] {
			std::error_code error;
			return REL::Module::get().version() == SKSE::RUNTIME_SSE_1_5_97 && Sources::Requested() &&
			       std::filesystem::is_regular_file(
				       "Data/SKSE/Plugins/CommunityShaders/FramePipelineUtilityWaterBridge.enable", error);
		}();
		return requested;
	}

	bool WaterBridgeInstalled(ID3D11DeviceContext* context) noexcept
	{
		return context && context == installed.load(std::memory_order_acquire) &&
		       waterQuery.load(std::memory_order_acquire);
	}

	void LegacyWaterFallback(ID3D11DeviceContext* context) noexcept
	{
		if (!context || context != installed.load(std::memory_order_acquire) || WaterBridgeInstalled(context))
			return;
		const std::scoped_lock lock(metadata);
		if (policy.Observing())
			policy.Reject(Denial::ConflictingProfile);
	}

	void UnsupportedFactory(Route route) noexcept
	{
		if (!Requested())
			return;
		{
			const std::scoped_lock lock(metadata);
			policy.SetRoute(route);
			if (policy.Read().phase == Phase::Requested || policy.Observing())
				policy.Reject(route == Route::FrameGenProxy ? Denial::FrameGenProxy : Denial::StreamlineBackend);
		}
		Sources::RevokeDevice();
	}

	void NativeFactoryReturned(Route route, const void* factory, ID3D11Device* device, ID3D11DeviceContext* context,
	    UINT creationFlags) noexcept
	{
		if (!Requested())
			return;
		bool replaced = false;
		{
			const std::scoped_lock lock(metadata);
			policy.SetRoute(route);
			if (policy.Observing()) {
				policy.Reject(Denial::ReplacedDevice);
				replaced = true;
			} else {
				if (policy.Read().phase != Phase::Requested || setupAttempted)
					return;
				setupAttempted = true;
			}
		}
		if (replaced) {
			Sources::RevokeDevice();
			return;
		}
		if (CaptureConflict())
			return;
		const auto module = SystemD3D11(factory);
		if (const auto reason = UnsupportedRuntime(); reason != Denial::Count) {
			Reject(reason);
			return;
		}
		EntryProof factoryProof;
		if (!module || factory != reinterpret_cast<const void*>(GetProcAddress(module, "D3D11CreateDeviceAndSwapChain")) ||
		    !CaptureNativeEntry(factory, module, factoryProof)) {
			SetFactoryWitness("factory", "exportOrEntryProof", factory, module);
			Reject(Denial::IndirectFactory);
			return;
		}
		if (!device || !context || (creationFlags & (D3D11_CREATE_DEVICE_SINGLETHREADED | D3D11_CREATE_DEVICE_DEBUG))) {
			Reject(Denial::InvalidContext);
			return;
		}
		Endpoints candidate;
		candidate.device = device;
		candidate.module = module;
		candidate.factoryProof = factoryProof;
		CaptureHiZDevice(candidate);
		auto** observed = Table(context);
		if (!CaptureContextTable(context, observed, candidate)) {
			Reject(Denial::ForeignTable);
			return;
		}
		if (!CaptureTable(Table(device), module, kDeviceSlots, candidate.deviceTable, "deviceTable")) {
			Reject(Denial::ForeignCode);
			return;
		}
		for (std::size_t i = 0; i < kOwnedSlots.size(); ++i) {
			const auto* method = candidate.originals[kOwnedSlots[i]];
			if (!CaptureNativeEntry(method, module, candidate.fingerprints[i])) {
				SetFactoryWitness("contextEntry", "entryProof", method, module, kOwnedSlots[i]);
				Reject(Denial::ForeignCode);
				return;
			}
		}
		candidate.layoutEntry = candidate.deviceTable.table[kCreateInputLayout];
		candidate.layoutCaptured = CaptureNativeEntry(candidate.layoutEntry, module, candidate.layoutFingerprint);
		if (context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE || device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_1) {
			Reject(Denial::InvalidContext);
			return;
		}
		ComPtr<ID3D11Device> actual;
		context->GetDevice(actual.GetAddressOf());
		if (actual.Get() != device) {
			Reject(Denial::DeviceAlias);
			return;
		}
		if (!AllContextAliases(device, context, candidate)) {
			Reject(Denial::ContextAlias);
			return;
		}
		ComPtr<ID3D11Multithread> lock;
		if (FAILED(context->QueryInterface(IID_PPV_ARGS(lock.GetAddressOf()))) || !lock) {
			SetFactoryWitness("multithreadTable", "queryInterface", nullptr, module);
			Reject(Denial::Protection);
			return;
		}
		candidate.threadTable = Table(lock.Get());
		SpanWitness threadSpan;
		if (!ReadImageSpan(candidate.threadTable, 7 * sizeof(void*), module, threadSpan)) {
			SetFactoryWitness("multithreadTable", threadSpan.reason, candidate.threadTable, module,
				static_cast<unsigned>(threadSpan.offset / sizeof(void*)), threadSpan.regions, threadSpan.offset);
			Reject(Denial::Protection);
			return;
		}
		for (std::size_t i = 0; i < kThreadSlots.size(); ++i) {
			const auto slot = kThreadSlots[i];
			const auto address = candidate.threadTable[slot];
			if (!CaptureNativeEntry(address, module, candidate.threadFingerprints[i])) {
				SetFactoryWitness("multithreadEntry", "entryProof", address, module, slot);
				Reject(Denial::Protection);
				return;
			}
			candidate.threadMethods[i] = address;
		}
		if (CaptureConflict())
			return;
		// A stock context can change its entire dispatch strategy here. Check
		// both sets of methods independently, and only forward the final set.
		struct ProtectionScope
		{
			ID3D11Multithread* thread;
			BOOL previous;
			bool published{};

			~ProtectionScope() noexcept
			{
				if (!published)
					thread->SetMultithreadProtected(previous);
			}
		} protection{ lock.Get(), lock->SetMultithreadProtected(TRUE) };
		if (!lock->GetMultithreadProtected()) {
			SetFactoryWitness("protectedContext", "flag", observed, module);
			Reject(Denial::Protection);
			return;
		}
		if (Table(context) != observed) {
			SetFactoryWitness("protectedContext", "changedAddress", Table(context), module);
			Reject(Denial::ForeignTable);
			return;
		}
		if (candidate.embeddedContext) {
			if (!CaptureContextTable(context, observed, candidate, true)) {
				Reject(Denial::ForeignTable);
				return;
			}
		} else if (std::memcmp(observed, candidate.originals.data(), sizeof(candidate.originals)) != 0) {
			SetFactoryWitness("protectedContext", "changedImageTable", observed, module);
			Reject(Denial::ForeignCode);
			return;
		}
		for (std::size_t i = 0; i < kOwnedSlots.size(); ++i) {
			const auto* method = candidate.originals[kOwnedSlots[i]];
			candidate.fingerprints[i] = {};
			if (!CaptureNativeEntry(method, module, candidate.fingerprints[i])) {
				SetFactoryWitness("protectedContext", "entryProof", method, module, kOwnedSlots[i]);
				Reject(Denial::ForeignCode);
				return;
			}
		}
		candidate.atlasCaptured = true;
		for (std::size_t i = 0; i < kAtlasSlots.size(); ++i) {
			if (!CaptureNativeEntry(candidate.originals[kAtlasSlots[i]], module, candidate.atlasFingerprints[i])) {
				candidate.atlasCaptured = false;
				break;
			}
		}
		candidate.ownerInputCaptured = CaptureNativeEntry(candidate.originals[kOwnerInput], module,
			candidate.ownerInputFingerprint);
		for (std::size_t i = 0; i < kReplaySlots.size(); ++i) {
			EntryProof proof;
			if (CaptureNativeEntry(candidate.originals[kReplaySlots[i]], module, proof))
				candidate.replayFingerprints[i] = proof;
		}
		candidate.queryTemplatesCaptured = CaptureKnownQueryTables(candidate);
		candidate.wrapped = { reinterpret_cast<void*>(&QueryHook<true>), reinterpret_cast<void*>(&QueryHook<false>),
			reinterpret_cast<void*>(&ExecuteHook) };
		for (std::size_t i = 0; i < candidate.wrapped.size(); ++i)
			std::memcpy(candidate.wrappedFingerprints[i].data(), candidate.wrapped[i], kFingerprintBytes);
		candidate.ShadowTable()[kBegin] = candidate.wrapped[0];
		candidate.ShadowTable()[kEnd] = candidate.wrapped[1];
		candidate.ShadowTable()[kExecute] = candidate.wrapped[2];
		if (Sources::Requested()) {
			bool writersNative = true;
			for (std::size_t i = 0; i < Sources::WriterSlots.size(); ++i) {
				const auto slot = Sources::WriterSlots[i];
				const auto hook = Sources::WriterHook(slot);
				if (!hook || !CaptureNativeEntry(candidate.originals[slot], module, candidate.writerFingerprints[i])) {
					SetFactoryWitness("writerEntry", "entryProof", candidate.originals[slot], module, slot);
					Sources::Detail::NoteWriterFailure("writer-native-entry");
					writersNative = false;
					break;
				}
				candidate.writerExpected[i] = hook;
				std::memcpy(candidate.writerHookBytes[i].data(), hook, kFingerprintBytes);
			}
			if (writersNative)
				candidate.writersStaged = Sources::StageWriterShadow(device, context, lock.Get(),
					candidate.originals, { candidate.ShadowTable(), kSlots }, candidate.layoutCaptured);
		}
		// Build the comparison operands before making the shadow callable.
		for (std::size_t i = 0; i < kOwnedSlots.size(); ++i)
			candidate.ownedExpected[i] = candidate.ShadowTable()[kOwnedSlots[i]];
		bool success{};
		if (candidate.embeddedContext)
			lock->Enter();
		const bool unchanged = !candidate.embeddedContext || (EmbeddedContextSpan(context, observed) &&
			Table(context) == observed && std::memcmp(observed, candidate.originals.data(), sizeof(candidate.originals)) == 0);
		if (!unchanged)
			SetFactoryWitness("embeddedContext", "changedBeforePublication", observed, module);
		{
			const std::scoped_lock guard(metadata);
			if (policy.Read().phase == Phase::Requested && unchanged) {
				endpoints = candidate;
				if (candidate.embeddedContext)
					endpoints.shadow[0] = endpoints.ShadowTable();
				auto* location = reinterpret_cast<PVOID volatile*>(context);
				// A callback may enter immediately after the new vtable is visible.
				// Publish its identity first. Metadata serialization finalizes the policy.
				installed.store(context, std::memory_order_release);
				if (InterlockedCompareExchangePointer(location, endpoints.ShadowTable(), observed) == observed) {
					policy.Publish();
					factoryWitness.embeddedCertified = candidate.embeddedContext;
					static_assert(kDeviceSlots[2] == 2 && kDevice3Slots[2] == 2);
					factoryWitness.steamRelease = candidate.deviceTable.fingerprints[2].overlayRelease &&
					                               candidate.device3Table.fingerprints[2].overlayRelease;
					success = true;
				} else {
					installed.store(nullptr, std::memory_order_release);
					policy.Reject(Denial::Publication);
				}
			} else if (!unchanged) {
				policy.Reject(Denial::Publication);
			}
		}
		if (candidate.embeddedContext)
			lock->Leave();
		if (success) {
			protection.published = true;
			return;
		}
		if (candidate.writersStaged)
			Sources::RevokeDevice();
	}

	bool InstallIndexed(ID3D11DeviceContext* context, IndexedCall hook, SaveIndexed save, WaterQuery water) noexcept
	{
		if (!context || context != installed.load(std::memory_order_acquire) || !hook || !save ||
		    (water && !WaterBridgeRequested()))
			return false;
		if (CaptureConflict())
			return false;
		NativeSection section(context);
		if (!section.Protected()) {
			Reject(Denial::Protection);
			return false;
		}
		IndexedCall native{};
		{
			const std::scoped_lock lock(metadata);
			if (policy.Read().phase != Phase::Tracking || endpoints.indexedHook)
				return false;
			if (!EndpointsIntact(context)) {
				policy.Reject(Denial::LateOwner);
				return false;
			}
			native = reinterpret_cast<IndexedCall>(endpoints.originals[kIndexed]);
		}
		auto* wrapper = reinterpret_cast<void*>(hook);
		HMODULE ours{};
		if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(&InstallIndexed), &ours) ||
		    !SafeRange(wrapper, kFingerprintBytes, ours, true)) {
			Reject(Denial::IndexedEndpoint);
			return false;
		}
		EntryProof waterProof;
		if (water && !CaptureNativeEntry(reinterpret_cast<const void*>(water), ours, waterProof)) {
			Reject(Denial::IndexedEndpoint);
			return false;
		}
		// Publish the original callable before the renderer can dispatch
		// through Indexed::thunk. The saver performs no COM or D3D calls.
		save(native);
		const std::scoped_lock lock(metadata);
		if (policy.Read().phase != Phase::Tracking || endpoints.indexedHook || !EndpointsIntact(context)) {
			policy.Reject(Denial::IndexedEndpoint);
			return false;
		}
		auto* indexSlot = reinterpret_cast<PVOID volatile*>(endpoints.ShadowTable() + kIndexed);
		endpoints.indexedHook = wrapper;
		std::memcpy(endpoints.indexedHookBytes.data(), wrapper, kFingerprintBytes);
		if (InterlockedCompareExchangePointer(indexSlot, wrapper, endpoints.originals[kIndexed]) != endpoints.originals[kIndexed]) {
			endpoints.indexedHook = nullptr;
			policy.Reject(Denial::IndexedEndpoint);
			return false;
		}
		// Later checks share metadata with the successful indexed publication.
		endpoints.ownedExpected[kIndexedOwned] = wrapper;
		if (water) {
			endpoints.waterQueryFingerprint = waterProof;
			waterQuery.store(water, std::memory_order_release);
		}
		return true;
	}

	void ClaimRenderer(ID3D11Device* device, ID3D11DeviceContext* context, bool indexedAvailable) noexcept
	{
		if (!Requested())
			return;
		if (CaptureConflict())
			return;
		bool publishWriters{};
		{
			const std::scoped_lock lock(metadata);
			policy.Indexed(indexedAvailable, false);
			if (policy.Read().phase == Phase::Requested) {
				policy.Reject(Denial::MissedFactory);
				return;
			}
			if (!policy.Observing())
				return;
			if (context != installed.load(std::memory_order_acquire) || device != endpoints.device)
				policy.Reject(Denial::ReplacedDevice);
			else if (!indexedAvailable || !endpoints.indexedHook)
				policy.Reject(Denial::IndexedEndpoint);
			else if (!EndpointsIntact(context))
				policy.Reject(Denial::LateOwner);
			else {
				policy.Indexed(true, true);
				policy.Claim();
				if (hizDeviceReport.startupCertified) {
					hizDeviceReport.rendererCertified = CheckHiZDevice(endpoints, "rendererClaim", hizDeviceReport.methods);
					hizDeviceReport.ownershipLost = !hizDeviceReport.rendererCertified;
				}
				publishWriters = endpoints.writersStaged;
			}
		}
		if (publishWriters) {
			NativeSection section(context);
			if (section.Protected())
				(void)Sources::WriterShadowPublished(context);
			else
				Sources::Detail::NoteWriterFailure("writer-renderer-lock");
		}
	}

	FactoryWitness ReadFactoryWitness() noexcept
	{
		const std::scoped_lock lock(metadata);
		return factoryWitness;
	}

	HiZDeviceReport ReadHiZDevice() noexcept
	{
		const std::scoped_lock lock(metadata);
		return hizDeviceReport;
	}

	Report Read() noexcept
	{
		const std::scoped_lock lock(metadata);
		auto report = policy.Read();
		report.waterBridge = waterQuery.load(std::memory_order_acquire) != nullptr;
		return report;
	}

	namespace
	{
		bool ScopeIdentity(ID3D11DeviceContext1* context) noexcept
		{
			if (policy.Read().phase != Phase::Certified)
				return false;
			if (const auto reason = UnsupportedRuntime(); reason != Denial::Count) {
				policy.Reject(reason);
				return false;
			}
			if (!context || context != installed.load(std::memory_order_acquire)) {
				policy.Reject(Denial::ReplacedDevice);
				return false;
			}
			return true;
		}

		bool ScopeCurrent(ID3D11DeviceContext1* context, bool countDenied) noexcept
		{
			if (!ScopeIdentity(context))
				return false;
			if (!endpoints.indexedHook || !EndpointsIntact(context)) {
				policy.Reject(Denial::LateOwner);
				return false;
			}
			if (policy.Read().activeQueries) {
				if (countDenied)
					policy.Deny(Denial::SensitiveQuery);
				return false;
			}
			return true;
		}
	}

	bool Recheck(ID3D11DeviceContext1* context) noexcept
	{
		if (!Requested() || insideEndpoint)
			return false;
		const std::scoped_lock lock(metadata);
		return ScopeCurrent(context, false);
	}

	bool CanProfileOutsideGuard() noexcept
	{
		if (insideDraw || insideEndpoint)
			return false;
		if (!Requested())
			return true;
		const std::scoped_lock lock(metadata);
		return !policy.Read().activeQueries;
	}

	bool EndProfilerTimestamp(ID3D11DeviceContext* context, ID3D11Query* query) noexcept
	{
		if (!query || !context || !insideDraw || insideEndpoint || profilerTimestamp ||
		    context != installed.load(std::memory_order_acquire))
			return false;
		{
			const std::scoped_lock lock(metadata);
			if (!ScopeCurrent(static_cast<ID3D11DeviceContext1*>(context), false))
				return false;
		}
		ProfilerTimestamp request{ query };
		profilerTimestamp = &request;
		context->End(query);
		profilerTimestamp = nullptr;
		return request.issued;
	}

	DrawGuard::DrawGuard(ID3D11DeviceContext1* context) noexcept :
		DrawGuard(context, nullptr, Capability::Utility) {}

	DrawGuard::DrawGuard(ID3D11DeviceContext1* context, IndexedCall expected, bool ownerInput) noexcept :
		DrawGuard(context, expected, ownerInput ? Capability::OwnerInput : Capability::Atlas) {}

	DrawGuard::DrawGuard(ID3D11DeviceContext1* context, IndexedCall expected, Capability capability) noexcept :
		context_(context)
	{
		if (!Requested() || !context)
			return;
		{
			const std::scoped_lock lock(metadata);
			if (policy.Read().phase != Phase::Certified)
				return;
			if (insideDraw || insideEndpoint) {
				policy.Reject(Denial::Reentrant);
				return;
			}
			if (!ScopeCurrent(context, true))
				return;
		}
		if (CaptureConflict())
			return;
		if (!GetNativeLock(context, nativeLock_)) {
			nativeLock_.Reset();
			Reject(Denial::Protection);
			return;
		}
		nativeLock_->Enter();
		const bool protectedContext = (capability == Capability::Utility || LockIntact(nativeLock_.Get())) &&
		                              nativeLock_->GetMultithreadProtected();
		{
			const std::scoped_lock lock(metadata);
			if (!protectedContext)
				policy.Reject(Denial::Protection);
			else if (ScopeCurrent(context, true) && policy.Admit()) {
				original_ = reinterpret_cast<IndexedCall>(endpoints.originals[kIndexed]);
				// No render or external callback follows the final base check.
				// Check the initial caller's capability in this same scope.
				if (capability != Capability::Utility && (!expected || expected != original_))
					policy.Reject(Denial::IndexedEndpoint);
				else if (CapabilityIntact(capability))
					admitted_ = insideDraw = true;
			}
		}
		if (!admitted_) {
			nativeLock_->Leave();
			nativeLock_.Reset();
		}
	}

	bool DrawGuard::Check(Capability capability) const noexcept
	{
		if (!admitted_ || !insideDraw || insideEndpoint)
			return false;
		{
			const std::scoped_lock lock(metadata);
			if (!ScopeIdentity(context_))
				return false;
		}
		// The guard still owns the critical section. Check the same proven
		// interface without dispatching another QueryInterface.
		if (!LockIntact(nativeLock_.Get()) || !nativeLock_->GetMultithreadProtected()) {
			Reject(Denial::Protection);
			return false;
		}
		const std::scoped_lock lock(metadata);
		return ScopeCurrent(context_, true) && CapabilityIntact(capability);
	}

	bool DrawGuard::CapabilityIntact(Capability capability) noexcept
	{
		if (capability == Capability::Utility)
			return true;
		return AtlasIntact() && (capability == Capability::Atlas ||
			(OwnerInputIntact() && (capability == Capability::OwnerInput || ReplayIntact())));
	}

	bool DrawGuard::MatchesOriginal(IndexedCall saved) const noexcept
	{
		if (!admitted_)
			return false;
		if (!saved || saved != original_) {
			Reject(Denial::IndexedEndpoint);
			return false;
		}
		return true;
	}

	bool DrawGuard::Recheck() const noexcept { return Check(Capability::Utility); }

	bool DrawGuard::Recheck(IndexedCall saved) const noexcept
	{
		return MatchesOriginal(saved) && Check(Capability::Utility);
	}

	bool DrawGuard::AtlasReady() const noexcept
	{
		return Check(Capability::Atlas);
	}

	bool DrawGuard::AtlasReady(IndexedCall expected, bool ownerInput) const noexcept
	{
		return MatchesOriginal(expected) && Check(ownerInput ? Capability::OwnerInput : Capability::Atlas);
	}

	bool DrawGuard::AtlasOwnerInputReady() const noexcept
	{
		return Check(Capability::OwnerInput);
	}

	bool DrawGuard::HiZDeviceReady() const noexcept
	{
		if (!Check(Capability::Atlas))
			return false;
		const std::scoped_lock lock(metadata);
		if (policy.Read().phase != Phase::Certified || !hizDeviceReport.rendererCertified || hizDeviceReport.ownershipLost)
			return false;
		++hizDeviceReport.liveChecks;
		if (CheckHiZDevice(endpoints, "guardedUse", hizDeviceReport.methods))
			return true;
		hizDeviceReport.ownershipLost = true;
		return false;
	}

	bool DrawGuard::ReplayReady(IndexedCall expected) const noexcept
	{
		return MatchesOriginal(expected) && Check(Capability::Replay);
	}

	IndexedCall DrawGuard::Original() const noexcept
	{
		return Recheck() ? original_ : nullptr;
	}

	DrawGuard::~DrawGuard()
	{
		if (admitted_)
			insideDraw = false;
		if (nativeLock_)
			nativeLock_->Leave();
	}

	const char* ReasonName(Denial reason) noexcept
	{
		constexpr std::array names{ "streamline_backend", "framegen_proxy", "conflicting_profile", "missed_factory", "indirect_factory",
			"invalid_context", "device_alias", "context_alias", "foreign_table", "foreign_code", "protection",
			"publication", "late_owner", "replaced_device", "unknown_query", "query_mismatch", "query_capacity",
			"sensitive_query", "command_list", "reentrant", "indexed_endpoint", "framegen_setting" };
		static_assert(names.size() == static_cast<std::size_t>(Denial::Count));
		const auto slot = static_cast<std::size_t>(reason);
		return slot < names.size() ? names[slot] : "invalid_denial";
	}

	const char* PhaseName(Phase phase) noexcept
	{
		constexpr std::array names{ "disabled", "requested", "tracking", "certified", "rejected", "revoked" };
		const auto slot = static_cast<std::size_t>(phase);
		return slot < names.size() ? names[slot] : "invalid_phase";
	}

	const char* RouteName(Route route) noexcept
	{
		constexpr std::array names{ "unknown", "vanilla", "upscaling_native", "streamline_backend", "framegen_proxy" };
		const auto slot = static_cast<std::size_t>(route);
		return slot < names.size() ? names[slot] : "invalid_route";
	}

}
