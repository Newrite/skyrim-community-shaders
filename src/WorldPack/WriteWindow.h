#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace WorldPack::Detail
{
	// A successful live native Map is the only source of write authority.
	// Instances are private to the admitted presenting thread and frame.
	struct WriteWindow
	{
		const void* buffer{};
		const void* data{};
		std::uint64_t serial{};
		const void* pending{};

		void Reset() noexcept
		{
			buffer = data = pending = nullptr;
			++serial;
		}

		void Invalidate(const void* resource) noexcept
		{
			if (buffer == resource || pending == resource)
				Reset();
		}

		// Invalidate before forwarding even when the previous call has yet to
		// return pData. Never let a nested owner renew an outer transaction.
		[[nodiscard]] std::uint64_t Begin(bool nativeVS, const void* resource) noexcept
		{
			if (!nativeVS) {
				Invalidate(resource);
				return 0;
			}
			const bool reentered = pending != nullptr;
			Reset();
			if (reentered || !resource)
				return 0;
			pending = resource;
			return serial;
		}

		void Finish(std::uint64_t ticket, const void* resource, const void* address) noexcept
		{
			if (!ticket || ticket != serial || pending != resource)
				return;
			Reset();
			if (address) {
				buffer = resource;
				data = address;
			}
		}

		[[nodiscard]] bool Matches(const void* resource, const void* address) const noexcept
		{
			return buffer && data && resource == buffer && address == data;
		}
	};

	inline thread_local constinit std::uintptr_t mapReturn{};
	inline thread_local constinit WriteWindow live{};

	struct Lease
	{
		std::uint64_t id{};
		std::uint64_t end{};
		[[nodiscard]] bool Open(std::uint64_t now, std::uint64_t current) const noexcept
		{
			return id && id == current && now < end;
		}
	};
	inline thread_local constinit Lease lease{};

	[[nodiscard]] inline bool Overlaps(std::uintptr_t a, std::size_t n, std::uintptr_t b, std::size_t m) noexcept
	{
		return a <= b ? b - a < n : a - b < m;
	}

	// CommonLib Trampoline::write_5branch emits FF 25 00000000 <absolute target>.
	[[nodiscard]] inline bool IsThunk(const void* stub, std::uintptr_t target) noexcept
	{
		constexpr unsigned char prefix[]{ 0xFF, 0x25, 0, 0, 0, 0 };
		std::uintptr_t result{};
		if (!stub || !target || std::memcmp(stub, prefix, sizeof(prefix)))
			return false;
		std::memcpy(&result, static_cast<const unsigned char*>(stub) + sizeof(prefix), sizeof(result));
		return result == target;
	}
}
