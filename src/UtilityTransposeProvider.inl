	inline constexpr std::uintptr_t kTransposeImportThunk = 0x134C1DC;
	inline constexpr std::uintptr_t kTransposeImportSlot = 0x150A0B8;
	inline constexpr std::uintptr_t kTransposeExportRva = 0xA870;
	inline constexpr std::array<unsigned char, 6> kTransposeImportBranch{ 0xFF, 0x25, 0xD6, 0xDE, 0x1B, 0x00 };
	inline constexpr std::array<unsigned char, 0x47> kTransposeLeaf{
		0x0F, 0x28, 0x22, 0x0F, 0x28, 0x52, 0x20, 0x0F, 0x28, 0xDC, 0x0F, 0xC6,
		0x5A, 0x10, 0x44, 0x0F, 0x28, 0xC2, 0x0F, 0xC6, 0x42, 0x30, 0x44, 0x0F,
		0x28, 0xCB, 0x0F, 0xC6, 0x62, 0x10, 0xEE, 0x0F, 0xC6, 0x52, 0x30, 0xEE,
		0x0F, 0xC6, 0xC8, 0x88, 0x0F, 0xC6, 0xD8, 0xDD, 0x0F, 0x28, 0xC4, 0x0F,
		0xC6, 0xC2, 0x88, 0x0F, 0xC6, 0xE2, 0xDD, 0x0F, 0x29, 0x41, 0x20, 0x0F,
		0x29, 0x09, 0x0F, 0x29, 0x59, 0x10, 0x0F, 0x29, 0x61, 0x30, 0xC3,
	};
	inline std::uintptr_t verifiedTranspose{};
	inline std::atomic_bool transposeProviderLost{};

	inline std::uintptr_t TransposeImport() noexcept
	{
		return *reinterpret_cast<const volatile std::uintptr_t*>(image + kTransposeImportSlot);
	}

	inline bool TransposeCodeMatches(std::uintptr_t target) noexcept
	{
		return std::memcmp(reinterpret_cast<const void*>(target), kTransposeLeaf.data(), kTransposeLeaf.size()) == 0;
	}

	inline bool TransposeProviderIntact() noexcept
	{
		if (!verifiedTranspose || transposeProviderLost.load(std::memory_order_relaxed))
			return false;
		if (At(kTransposeImportThunk, kTransposeImportBranch) &&
		    TransposeImport() == verifiedTranspose && TransposeCodeMatches(verifiedTranspose))
			return true;
		transposeProviderLost.store(true, std::memory_order_release);
		return false;
	}

	inline bool LocalTransposeModule(HMODULE module) noexcept
	{
		std::array<wchar_t, MAX_PATH> process{}, library{};
		const auto processLength = ::GetModuleFileNameW(nullptr, process.data(), static_cast<DWORD>(process.size()));
		const auto libraryLength = ::GetModuleFileNameW(module, library.data(), static_cast<DWORD>(library.size()));
		if (!processLength || !libraryLength || processLength >= process.size() || libraryLength >= library.size())
			return false;
		const std::wstring_view processPath{ process.data(), processLength }, libraryPath{ library.data(), libraryLength };
		const auto processSlash = processPath.find_last_of(L"\\/");
		const auto librarySlash = libraryPath.find_last_of(L"\\/");
		if (processSlash == std::wstring_view::npos || librarySlash == std::wstring_view::npos)
			return false;
		const auto name = libraryPath.substr(librarySlash + 1);
		return ::CompareStringOrdinal(name.data(), static_cast<int>(name.size()), L"d3dx9_42.dll", -1, TRUE) == CSTR_EQUAL &&
		       ::CompareStringOrdinal(processPath.data(), static_cast<int>(processSlash), libraryPath.data(),
		           static_cast<int>(librarySlash), TRUE) == CSTR_EQUAL;
	}

	inline bool CaptureTransposeProvider() noexcept
	{
		if (!At(kTransposeImportThunk, kTransposeImportBranch))
			return false;
		const auto target = TransposeImport();
		if (!target)
			return false;
		MEMORY_BASIC_INFORMATION region{};
		if (!::VirtualQuery(reinterpret_cast<const void*>(target), &region, sizeof(region)) ||
		    region.State != MEM_COMMIT || region.Type != MEM_IMAGE || region.Protect != PAGE_EXECUTE_READ)
			return false;
		const auto base = reinterpret_cast<std::uintptr_t>(region.AllocationBase);
		const auto offset = target - reinterpret_cast<std::uintptr_t>(region.BaseAddress);
		const auto module = static_cast<HMODULE>(region.AllocationBase);
		if (target - base != kTransposeExportRva || offset > region.RegionSize ||
		    kTransposeLeaf.size() > region.RegionSize - offset || !LocalTransposeModule(module) ||
		    reinterpret_cast<std::uintptr_t>(::GetProcAddress(module, "D3DXMatrixTranspose")) != target ||
		    !TransposeCodeMatches(target) || TransposeImport() != target)
			return false;
		verifiedTranspose = target;
		return true;
	}
