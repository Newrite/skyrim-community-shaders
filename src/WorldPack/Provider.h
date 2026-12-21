#pragma once

#include "WriteWindow.h"

#include <array>
#include <atomic>
#include <filesystem>
#include <fstream>

namespace WorldPack::Detail
{
	// An immediate context can share its vtable with deferred contexts.
	// Restrict this monitor to the original engine context.
	inline bool watch{};
	inline std::atomic<std::uint64_t> active{};
	inline std::atomic<DWORD> writingThread{};
	inline std::atomic<bool> crossThread{};

	struct Provider
	{
		using Code = std::array<std::uint8_t, 24>;

		struct Entry
		{
			std::uintptr_t before{};
			std::uintptr_t after{};
			std::uintptr_t forward{};
			Code native{}, patched{}, saved{};
		};

		ID3D11DeviceContext* context{};
		std::array<Entry, 2> entries{};
		const char* status{ "uninitialized" };
		bool accepted{};

		// Record system provenance before CS attaches its existing detours.
		static bool DirectEntry(std::uintptr_t address, Code& code) noexcept
		{
			try {
				const auto module = GetModuleHandleW(L"d3d11.dll");
				if (!module)
					return false;
				const auto start = reinterpret_cast<std::uintptr_t>(module);
				const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(start);
				const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(start + dos->e_lfanew);
				if (address < start || address - start >= nt->OptionalHeader.SizeOfImage)
					return false;
				const auto delta = address - start;
				auto section = IMAGE_FIRST_SECTION(nt);
				for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section) {
					if (!(section->Characteristics & IMAGE_SCN_MEM_EXECUTE) || delta < section->VirtualAddress)
						continue;
					const auto offset = delta - section->VirtualAddress;
					if (offset + code.size() > section->SizeOfRawData || offset + code.size() > section->Misc.VirtualSize)
						continue;
					wchar_t path[MAX_PATH]{};
					const auto len = GetModuleFileNameW(module, path, MAX_PATH);
					if (len == 0 || len >= MAX_PATH)
						return false;
					wchar_t system[MAX_PATH]{};
					const auto length = GetSystemDirectoryW(system, MAX_PATH);
					if (!length || length >= MAX_PATH)
						return false;
					const auto target = std::filesystem::path{ system } / L"d3d11.dll";
					if (CompareStringOrdinal(target.c_str(), -1, path, -1, TRUE) != CSTR_EQUAL)
						return false;
					std::ifstream file(std::filesystem::path{ path }, std::ios::binary);
					file.seekg(static_cast<std::streamoff>(section->PointerToRawData + offset));
					return file.read(reinterpret_cast<char*>(code.data()), code.size()) && std::memcmp(reinterpret_cast<const void*>(address), code.data(), code.size()) == 0;
				}
			} catch (...) {
				return false;
			}
			return false;
		}

		[[nodiscard]] std::uintptr_t Slot(unsigned index) const noexcept
		{
			return (*reinterpret_cast<const std::uintptr_t* const*>(context))[14 + index];
		}

		void Begin(ID3D11DeviceContext* target) noexcept
		{
			accepted = false;
			context = nullptr;
			if (!watch)
				return;
			status = "deferredOrInvalid";
			if (!target || target->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
				return;
			context = target;
			for (unsigned i = 0; i < entries.size(); ++i) {
				auto& entry = entries[i];
				entry.before = Slot(i);
				if (!DirectEntry(entry.before, entry.native)) {
					status = i == 0 ? "foreignMap" : "foreignUnmap";
					context = nullptr;
					return;
				}
			}
			status = "pending";
		}

		void Finish(const std::array<std::uintptr_t, 2>& forwards,
			const std::array<std::uintptr_t, 2>& hooks) noexcept
		{
			if (!watch || !context)
				return;
			for (unsigned i = 0; i < entries.size(); ++i) {
				auto& e = entries[i];
				e.after = Slot(i);
				e.forward = forwards[i];
				std::memcpy(e.patched.data(), reinterpret_cast<const void*>(e.before), e.patched.size());
				// Support CS's Detours path and its existing vtable fallback.
				const bool detoured = e.after == e.before && e.forward && e.forward != e.before &&
				                      e.patched[0] == 0xE9 && e.native != e.patched;
				const bool replaced = e.after == hooks[i] && e.forward == e.before && e.native == e.patched;
				if (!detoured && !replaced) {
					status = i == 0 ? "mapChain" : "unmapChain";
					return;
				}
				std::memcpy(e.saved.data(), reinterpret_cast<const void*>(e.forward), e.saved.size());
			}
			accepted = true;
			status = "systemBeforeCS";
		}

		[[nodiscard]] bool Intact(ID3D11DeviceContext* target) const noexcept
		{
			if (!accepted || context != target)
				return false;
			for (unsigned i = 0; i < entries.size(); ++i) {
				const auto& e = entries[i];
				if (e.after != Slot(i) ||
					std::memcmp(e.patched.data(), reinterpret_cast<const void*>(e.before), e.patched.size()) ||
					std::memcmp(e.saved.data(), reinterpret_cast<const void*>(e.forward), e.saved.size()))
					return false;
			}
			return true;
		}
	};
	inline Provider provider{};

	[[nodiscard]] inline bool OwnerCall(ID3D11DeviceContext* context) noexcept
	{
		if (!watch || context != provider.context)
			return false;
		const auto owner = writingThread.load(std::memory_order_acquire);
		if (!owner)
			return false;
		if (owner != GetCurrentThreadId()) {
			crossThread.store(true, std::memory_order_release);
			return false;
		}
		return lease.Open(GetTickCount64(), active.load(std::memory_order_acquire)) &&
		       !crossThread.load(std::memory_order_acquire);
	}
}
