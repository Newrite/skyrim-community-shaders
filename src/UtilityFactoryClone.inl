		struct SpanWitness
		{
			MEMORY_BASIC_INFORMATION memory{};
			std::size_t offset{}, regions{};
			const char* reason{ "ok" };
		};

		bool ReadImageSpan(const void* ptr, std::size_t bytes, HMODULE module, SpanWitness& witness) noexcept
		{
			auto cursor = reinterpret_cast<std::uintptr_t>(ptr);
			for (; witness.offset < bytes; ++witness.regions) {
				auto& region = witness.memory;
				if (!cursor || !VirtualQuery(reinterpret_cast<const void*>(cursor), &region, sizeof(region))) {
					witness.reason = "address";
					return false;
				}
				if (region.State != MEM_COMMIT || region.Type != MEM_IMAGE || region.AllocationBase != module) {
					witness.reason = "imageOwner";
					return false;
				}
				if (region.Protect != PAGE_READONLY && region.Protect != PAGE_EXECUTE_READ) {
					witness.reason = "imageProtection";
					return false;
				}
				const auto start = reinterpret_cast<std::uintptr_t>(region.BaseAddress);
				if (cursor < start || cursor - start >= region.RegionSize) {
					witness.reason = "extent";
					return false;
				}
				const auto chunk = (std::min)(bytes - witness.offset, region.RegionSize - (cursor - start));
				witness.offset += chunk;
				cursor += chunk;
			}
			return true;
		}

		FactoryWitness DescribeFactoryEndpoint(const char* stage, const char* reason, const void* address, HMODULE module,
			unsigned slot = UINT_MAX, std::size_t regions = 0, std::size_t offset = 0) noexcept
		{
			FactoryWitness report;
			report.stage = stage;
			report.reason = reason;
			report.slot = slot;
			report.regions = static_cast<std::uint32_t>(regions);
			report.offset = static_cast<std::uint32_t>(offset);
			MEMORY_BASIC_INFORMATION memory{};
			if (address && VirtualQuery(address, &memory, sizeof(memory))) {
				report.state = memory.State;
				report.kind = memory.Type;
				report.protection = memory.Protect;
				report.systemImage = memory.Type == MEM_IMAGE && memory.AllocationBase == module;
				if (report.systemImage)
					report.rva = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(address) -
						reinterpret_cast<std::uintptr_t>(module));
				if (memory.Type == MEM_IMAGE) {
					std::array<char, MAX_PATH> path{};
					const auto length = GetModuleFileNameA(static_cast<HMODULE>(memory.AllocationBase), path.data(),
						static_cast<DWORD>(path.size()));
					if (length && length < path.size()) {
						const auto* name = std::strrchr(path.data(), '\\');
						strncpy_s(report.module.data(), report.module.size(), name ? name + 1 : path.data(), _TRUNCATE);
					}
				}
			}
			return report;
		}

		void SetFactoryWitness(const char* stage, const char* reason, const void* address, HMODULE module,
			unsigned slot = UINT_MAX, std::size_t regions = 0, std::size_t offset = 0) noexcept
		{
			const auto report = DescribeFactoryEndpoint(stage, reason, address, module, slot, regions, offset);
			const std::scoped_lock lock(metadata);
			factoryWitness = report;
		}

		bool EmbeddedContextSpan(const void* context, void* const* table) noexcept
		{
			const auto object = reinterpret_cast<std::uintptr_t>(context);
			if (!object || reinterpret_cast<std::uintptr_t>(table) != object + sizeof(void*))
				return false;
			MEMORY_BASIC_INFORMATION memory{};
			if (!VirtualQuery(context, &memory, sizeof(memory)) || memory.State != MEM_COMMIT ||
			    memory.Type != MEM_PRIVATE || memory.Protect != PAGE_READWRITE)
				return false;
			const auto offset = object - reinterpret_cast<std::uintptr_t>(memory.BaseAddress);
			return offset <= memory.RegionSize && (kSlots + 1) * sizeof(void*) <= memory.RegionSize - offset;
		}

		template <class T>
		bool DiskRead(std::ifstream& file, std::streamoff at, T& data)
		{
			return file.seekg(at) && file.read(reinterpret_cast<char*>(&data), sizeof(data));
		}

		const char* VerifyPinnedSystemModule(HMODULE module, bool protectedVariant, unsigned& failedSlot) noexcept
		{
			using namespace NativeClone19041;
			try {
				const auto base = reinterpret_cast<std::uintptr_t>(module);
				if (!SafeRange(reinterpret_cast<const void*>(base + kNtOffset), sizeof(IMAGE_NT_HEADERS64), module, false))
					return "imageHeaders";
				const auto& loaded = *reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + kNtOffset);
				const auto build = [base](const IMAGE_NT_HEADERS64& h, bool inProcess) {
					const bool imageBase = h.OptionalHeader.ImageBase == kPreferredBase ||
					                       (inProcess && h.OptionalHeader.ImageBase == base);
					return h.Signature == IMAGE_NT_SIGNATURE && h.FileHeader.Machine == IMAGE_FILE_MACHINE_AMD64 &&
					       h.FileHeader.TimeDateStamp == kTimestamp && h.OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC &&
					       imageBase && h.OptionalHeader.SizeOfImage == kImageBytes && h.OptionalHeader.CheckSum == kChecksum;
				};
				if (!build(loaded, true))
					return "unpinnedImage";
				std::array<wchar_t, MAX_PATH> path{};
				const auto name = GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size()));
				if (!name || name >= path.size())
					return "imagePath";
				std::ifstream file(std::filesystem::path(path.data()), std::ios::binary | std::ios::ate);
				if (!file || file.tellg() != static_cast<std::streamoff>(kDiskBytes))
					return "diskSize";
				IMAGE_NT_HEADERS64 disk{};
				if (!DiskRead(file, kNtOffset, disk) || !build(disk, false))
					return "diskHeaders";
				std::array<std::uint64_t, kStockRvas.size()> words{};
				if (!DiskRead(file, kDiskTable, words))
					return "diskTableRead";
				for (std::size_t i = 0; i < words.size(); ++i)
					if (words[i] != kPreferredBase + kStockRvas[i])
						return "diskTableWords";
				const auto proof = [&]<std::size_t N>(std::uintptr_t rva, std::streamoff raw, const std::array<unsigned char, N>& expected) {
					std::array<unsigned char, N> bytes{};
					const auto* actual = reinterpret_cast<const void*>(base + rva);
					return DiskRead(file, raw, bytes) && bytes == expected && SafeRange(actual, N, module, true) &&
					       std::memcmp(actual, expected.data(), N) == 0;
				};
				if (!proof(kCopyRva, kCopyRaw, kCopyBytes) || !proof(kSpecializeRva, kSpecializeRaw, kSpecializeBytes) ||
				    !proof(kFlushRva, kFlushRaw, kFlushBytes) || !proof(kFlush1Rva, kFlush1Raw, kFlush1Bytes))
					return "constructorOrFlushBytes";
				if (protectedVariant) {
					static_assert(kProtectedRvas.size() == kSlots && kProtectedDiskOffsets.size() == kSlots);
					for (unsigned slot = 0; slot < kSlots; ++slot) {
						std::array<unsigned char, kFingerprintBytes> bytes{};
						const auto* actual = reinterpret_cast<const void*>(base + kProtectedRvas[slot]);
						if (!DiskRead(file, kProtectedDiskOffsets[slot], bytes) ||
						    !SafeRange(actual, bytes.size(), module, true) ||
						    std::memcmp(actual, bytes.data(), bytes.size())) {
							failedSlot = slot;
							return "protectedEntryDiskBytes";
						}
					}
				}
				return nullptr;
			} catch (...) {
				return "diskRead";
			}
		}

		bool CaptureContextTable(ID3D11DeviceContext* context, void** observed, Endpoints& candidate,
			bool protectedVariant = false) noexcept
		{
			const auto module = candidate.module;
			const auto addr = reinterpret_cast<std::uintptr_t>(observed);
			const auto* prefix = addr >= sizeof(void*) ? reinterpret_cast<const void*>(addr - sizeof(void*)) : nullptr;
			SpanWitness span;
			if (ReadImageSpan(prefix, sizeof(candidate.shadow), module, span)) {
				candidate.originalTable = observed;
				std::memcpy(candidate.originals.data(), observed, sizeof(candidate.originals));
				candidate.referenceOriginals = candidate.originals;
				std::memcpy(candidate.shadow.data(), prefix, sizeof(candidate.shadow));
				SetFactoryWitness("contextImage", "ok", observed, module, UINT_MAX, span.regions);
				return true;
			}
			if (!EmbeddedContextSpan(context, observed)) {
				const auto detail = span.offset < sizeof(void*) ? "contextPrefix" : "contextTable";
				const auto slot = span.offset < sizeof(void*) ? UINT_MAX :
					static_cast<unsigned>((span.offset - sizeof(void*)) / sizeof(void*));
				SetFactoryWitness(detail, span.reason, reinterpret_cast<const void*>(reinterpret_cast<std::uintptr_t>(prefix) +
					span.offset), module, slot, span.regions, span.offset);
				return false;
			}
			using namespace NativeClone19041;
			const auto base = reinterpret_cast<std::uintptr_t>(module);
			unsigned failedSlot = UINT_MAX;
			if (const auto* failure = VerifyPinnedSystemModule(module, protectedVariant, failedSlot)) {
				const auto* failed = failedSlot < kSlots ?
					reinterpret_cast<const void*>(base + kProtectedRvas[failedSlot]) : observed;
				SetFactoryWitness(protectedVariant ? "embeddedProtected" : "embeddedContext", failure, failed, module, failedSlot);
				return false;
			}
			auto** canonical = reinterpret_cast<void**>(base + kTemplateRva);
			SpanWitness canonicalSpan;
			if (!ReadImageSpan(canonical - 1, sizeof(candidate.shadow), module, canonicalSpan)) {
				SetFactoryWitness("contextTemplate", canonicalSpan.reason, canonical - 1, module);
				return false;
			}
			for (std::size_t i = 0; i < kStockRvas.size(); ++i) {
				if ((canonical - 1)[i] != reinterpret_cast<void*>(base + kStockRvas[i])) {
					SetFactoryWitness("contextTemplate", "loadedTableWords", &((canonical - 1)[i]), module,
						i ? static_cast<unsigned>(i - 1) : UINT_MAX);
					return false;
				}
			}
			const bool specialized = observed[111] == reinterpret_cast<void*>(base + kFlushRva);
			for (unsigned i = 0; i < kSlots; ++i) {
				const auto delta = i == 111 ? kFlushRva : i == 144 ? kFlush1Rva : 0;
				const auto* expected = protectedVariant ? reinterpret_cast<void*>(base + kProtectedRvas[i]) :
					(specialized && delta ? reinterpret_cast<void*>(base + delta) : canonical[i]);
				if (observed[i] != expected) {
					SetFactoryWitness(protectedVariant ? "embeddedProtected" : "embeddedContext",
						"slotMismatch", observed[i], module, i);
					return false;
				}
			}
			candidate.originalTable = canonical;
			candidate.embeddedContext = true;
			std::memcpy(candidate.referenceOriginals.data(), canonical, sizeof(candidate.referenceOriginals));
			std::memcpy(candidate.originals.data(), observed, sizeof(candidate.originals));
			std::copy(candidate.originals.begin(), candidate.originals.end(), candidate.ShadowTable());
			SetFactoryWitness(protectedVariant ? "embeddedProtected" : "embeddedContext",
				protectedVariant ? "protected149" : (specialized ? "stockFlushPair" : "stockTemplate"), observed, module);
			return true;
		}
