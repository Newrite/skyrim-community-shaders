#pragma once

#include "UtilityQueryPolicy.h"

#include <d3d11_4.h>
#include <wrl/client.h>

namespace UtilityQueryObserver
{
	using IndexedCall = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, INT);
	using SaveIndexed = void(*)(IndexedCall) noexcept;
	using WaterQuery = void(*)(ID3D11DeviceContext*, ID3D11Asynchronous*, bool begin) noexcept;

	void Configure(bool requested, bool conflictingProfile) noexcept;
	[[nodiscard]] bool Requested() noexcept;
	[[nodiscard]] bool WaterBridgeRequested() noexcept;
	[[nodiscard]] bool WaterBridgeInstalled(ID3D11DeviceContext*) noexcept;
	void LegacyWaterFallback(ID3D11DeviceContext*) noexcept;
	void UnsupportedFactory(Route route) noexcept;
	void NativeFactoryReturned(Route route, const void* factory, ID3D11Device*, ID3D11DeviceContext*, UINT flags) noexcept;
	void ClaimRenderer(ID3D11Device*, ID3D11DeviceContext*, bool indexedAvailable) noexcept;

	// DrawSurvey uses the certified shadow slot when it is still available.
	// Failure leaves normal observation-only installation to DrawSurvey.
	[[nodiscard]] bool InstallIndexed(ID3D11DeviceContext*, IndexedCall hook, SaveIndexed save,
		WaterQuery water = nullptr) noexcept;

	struct FactoryWitness
	{
		const char* stage{ "notAttempted" };
		const char* reason{ "none" };
		std::array<char, 96> module{};
		std::uint32_t slot{ UINT_MAX }, regions{}, offset{}, state{}, kind{}, protection{}, rva{};
		bool systemImage{}, embeddedCertified{}, steamRelease{};
	};
	[[nodiscard]] FactoryWitness ReadFactoryWitness() noexcept;
	struct HiZDeviceReport
	{
		std::array<FactoryWitness, 2> methods;
		std::uint64_t liveChecks{};
		bool startupCertified{}, rendererCertified{}, ownershipLost{};
	};
	[[nodiscard]] HiZDeviceReport ReadHiZDevice() noexcept;
	[[nodiscard]] Report Read() noexcept;
	// Only the CS profiler's known timestamp object can request this one-shot guarded route.
	[[nodiscard]] bool EndProfilerTimestamp(ID3D11DeviceContext*, ID3D11Query*) noexcept;
	[[nodiscard]] bool CanProfileOutsideGuard() noexcept;
	[[nodiscard]] const char* PhaseName(Phase) noexcept;
	[[nodiscard]] const char* RouteName(Route) noexcept;
	[[nodiscard]] const char* ReasonName(Denial) noexcept;

	// Advisory only. A replacement needs the live native section below.
	[[nodiscard]] bool Recheck(ID3D11DeviceContext1*) noexcept;

	class DrawGuard
	{
	public:
		explicit DrawGuard(ID3D11DeviceContext1*) noexcept;
		DrawGuard(ID3D11DeviceContext1*, IndexedCall expected, bool ownerInput) noexcept;
		~DrawGuard();
		DrawGuard(const DrawGuard&) = delete;
		DrawGuard& operator=(const DrawGuard&) = delete;
		[[nodiscard]] bool Safe() const noexcept { return admitted_; }
		[[nodiscard]] bool Recheck() const noexcept;
		[[nodiscard]] bool Recheck(IndexedCall saved) const noexcept;
		// Additional native endpoints for indirect depth submission. A failed
		// Atlas proof leaves ordinary Utility draw authority intact.
		[[nodiscard]] bool AtlasReady() const noexcept;
		[[nodiscard]] bool AtlasReady(IndexedCall expected, bool ownerInput) const noexcept;
		[[nodiscard]] bool AtlasOwnerInputReady() const noexcept;
		[[nodiscard]] bool HiZDeviceReady() const noexcept;
		// Native private replay also saves and restores whole/ranged VS bindings.
		[[nodiscard]] bool ReplayReady(IndexedCall expected) const noexcept;
		[[nodiscard]] IndexedCall Original() const noexcept;

	private:
		enum class Capability { Utility, Atlas, OwnerInput, Replay };
		DrawGuard(ID3D11DeviceContext1*, IndexedCall expected, Capability) noexcept;
		[[nodiscard]] static bool CapabilityIntact(Capability capability) noexcept;
		[[nodiscard]] bool Check(Capability) const noexcept;
		[[nodiscard]] bool MatchesOriginal(IndexedCall) const noexcept;

		ID3D11DeviceContext1* context_{};
		IndexedCall original_{};
		Microsoft::WRL::ComPtr<ID3D11Multithread> nativeLock_;
		bool admitted_{};
	};
}
