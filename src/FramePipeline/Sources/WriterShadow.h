#pragma once

#include <array>
#include <span>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Multithread;

namespace FramePipeline::Sources
{
	inline constexpr std::array<unsigned, 9> WriterSlots{ 46, 47, 48, 49, 57, 115, 116, 117, 136 };

	void* WriterHook(unsigned slot) noexcept;

	// Only the checked System32 Utility query owner calls these. Staging uses
	// the candidate slot arrays ahead of shadow publication; the second call
	// follows renderer claim and the installed host Map/Unmap forwarders.
	bool StageWriterShadow(ID3D11Device*, ID3D11DeviceContext*, ID3D11Multithread*,
		std::span<void* const> original, std::span<void*> shadow, bool nativeLayoutEndpoint) noexcept;
	bool WriterShadowPublished(ID3D11DeviceContext*) noexcept;
	bool WriterShadowIntact(ID3D11DeviceContext*) noexcept;

	namespace Detail
	{
		void NoteWriterFailure(const char*) noexcept;
		bool ActivateSources() noexcept;
		ID3D11Device* CreationDevice() noexcept;
		bool ActiveContextIntact() noexcept;
	}
}
