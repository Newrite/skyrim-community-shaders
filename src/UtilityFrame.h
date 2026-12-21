#pragma once

#include <array>
#include <cstdint>

struct ID3D11Buffer;
struct ID3D11DeviceContext;
struct ID3D11Resource;

namespace UtilityFrame
{
	void BeforeInstall(ID3D11DeviceContext* context) noexcept;
	void AfterInstall(std::uintptr_t mapForward, std::uintptr_t unmapForward,
		std::uintptr_t mapHook, std::uintptr_t unmapHook) noexcept;

	std::uint64_t BeforeMap(const void* returnPC, const void* returnSlot, ID3D11DeviceContext* context,
		ID3D11Resource* resource, unsigned subresource, unsigned type, unsigned flags) noexcept;
	void AfterMap(std::uint64_t ticket, ID3D11DeviceContext* context, ID3D11Resource* resource, bool mapped) noexcept;
	std::uint64_t BeforeUnmap(const void* returnPC, const void* returnSlot, ID3D11DeviceContext* context,
		ID3D11Resource* resource, unsigned subresource) noexcept;
	void AfterUnmap(std::uint64_t ticket, ID3D11DeviceContext* context, ID3D11Resource* resource) noexcept;

	// A true receipt must be ended after the original immediate-context write.
	[[nodiscard]] bool BeginExternalWrite(ID3D11Resource* destination) noexcept;
	void EndExternalWrite() noexcept;
	[[nodiscard]] bool SealWriterIdentities() noexcept;
	[[nodiscard]] bool Matches(ID3D11DeviceContext* context, ID3D11Buffer* buffer) noexcept;
	[[nodiscard]] std::uint64_t Epoch() noexcept;
	[[nodiscard]] bool ReadProjection(ID3D11DeviceContext*, ID3D11Buffer*, std::uint64_t epoch,
		std::array<std::uint32_t, 16>& out) noexcept;
	bool Stable(ID3D11DeviceContext* context) noexcept;
	enum RouteFlag : std::uint32_t
	{
		SeenBefore = 1u << 0, DiskRoot = 1u << 1, RelativeRoot = 1u << 2, DiskTerminal = 1u << 3,
		SeenAfter = 1u << 4, SameSlot = 1u << 5, RootChanged = 1u << 6, TerminalChanged = 1u << 7,
		TerminalRelative = 1u << 8, DistinctForward = 1u << 9, PrivateForward = 1u << 10, VtableHook = 1u << 11
	};
	[[nodiscard]] std::uint32_t RouteFlags(unsigned slotIndex) noexcept;
	[[nodiscard]] const char* Status() noexcept;
}
