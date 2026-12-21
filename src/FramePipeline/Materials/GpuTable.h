#pragma once

#include "Book.h"

#include <d3d11.h>
#include <wrl/client.h>

#include <memory>

namespace FramePipeline::Materials
{
	struct UploadAuthority
	{
		bool (*current)(void*) noexcept{};
		void* cookie{};
	};

	struct PublishedDelta
	{
		Word rows{}, spans{};
		bool authorityLost{};
	};

	/** @brief Private renderer-owned SRV. Methods are serialized on the certified immediate owner. */
	class GpuTable
	{
	public:
		GpuTable() = default;
		GpuTable(const GpuTable&) = delete;
		GpuTable& operator=(const GpuTable&) = delete;
		~GpuTable();

		[[nodiscard]] bool Initialize(ID3D11Device*, ID3D11DeviceContext*, Serial deviceEpoch, const Limits& = {}) noexcept;
		[[nodiscard]] bool BeginFrame(Serial frame) noexcept;
		[[nodiscard]] std::optional<Ref> Intern(const Descriptor&, Serial submissionSerial) noexcept;
		[[nodiscard]] bool Matches(Ref, const Descriptor&) const noexcept;
		[[nodiscard]] bool Touch(Ref, Serial submissionSerial) noexcept;
		[[nodiscard]] PublishedDelta Publish(Serial submissionSerial, UploadAuthority) noexcept;

		// Only borrow after a successful Touch and after independently checking native resources.
		[[nodiscard]] ID3D11ShaderResourceView* Borrow() const noexcept;
		[[nodiscard]] bool Invalidate(Ref) noexcept;
		[[nodiscard]] bool InvalidateAll() noexcept;
		[[nodiscard]] bool Reclaim(Serial completedSerial) noexcept;
		void Close() noexcept;

	private:
		[[nodiscard]] bool Owner() const noexcept;

		std::unique_ptr<Book> book;
		Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
		Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
		Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
		Limits caps;
		Serial frame{};
		Word rows{}, spans{}, cursor{};
		DWORD thread{};
		bool busy{};
	};
}
