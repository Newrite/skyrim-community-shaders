#pragma once

#include "Policy.h"
#include "FramePipeline/Sources/StaticSources.h"

#include <array>
#include <memory>

#include <d3d11.h>
#include <wrl/client.h>

namespace FramePipeline::Residency
{
	class Preparation;

	enum class Admission : std::size_t
	{
		Existing, Uploaded, Owner, Source, Range, Timeline, ScanBudget, UploadBudget,
		BadIndex, BadPosition, Authority, Capacity, Allocation, ResidentIndexBound, Pending, Count
	};

	struct Receipt
	{
		Slice slice;
		Admission status{ Admission::Owner };
	};

	struct UploadAuthority
	{
		bool (*current)(void*, SourceKey) noexcept{};
		void* cookie{};
	};

	struct Views
	{
		ID3D11ShaderResourceView* positions{};   // VS t61, StructuredBuffer<float3>.
		ID3D11ShaderResourceView* indices{};     // Scatter CS t1, DXBC must match indexStorage.
		Word positionCapacity{}, indexCapacity{};
		std::uint64_t arena{};
		ID3D11Buffer* residentIndex{};  // Optional R16 IB at offset zero. Use bound.first/count unchanged.
		IndexStorage indexStorage{ IndexStorage::Structured32 };
	};

	struct Report
	{
		Inventory inventory;
		Budget frame;
		std::array<std::uint64_t, static_cast<std::size_t>(Admission::Count)> outcomes{};
	};

	/// Owns the canonical immediate-context atlas. All methods run on the renderer owner.
	class Atlas
	{
	public:
		Atlas();
		~Atlas();
		Atlas(const Atlas&) = delete;
		Atlas& operator=(const Atlas&) = delete;

		/// Allocate fixed buffers after native context certification. The R16 IB is opt-in.
		[[nodiscard]] bool Initialize(ID3D11Device* device, ID3D11DeviceContext* context,
			std::uint64_t deviceEpoch, const Limits& limits = {}) noexcept;

		/// Reset per-frame admission budgets once for each monotonically increasing frame.
		[[nodiscard]] bool BeginFrame(std::uint64_t frame) noexcept;

		/// Upload a retained whole native source. The serial covers the uploads as well as future reads.
		[[nodiscard]] Receipt Admit(const SourcePayload& input, std::uint64_t submissionSerial,
			UploadAuthority authority) noexcept;

		/// Queue a cold immutable source without blocking. Call after Lookup misses.
		[[nodiscard]] QueueResult Queue(const Sources::Snapshot& source) noexcept;

		/// Under current native owner authority, upload only completed worker data.
		[[nodiscard]] Receipt AdmitReady(const Sources::Snapshot& source, std::uint64_t submissionSerial,
			UploadAuthority authority) noexcept;

		/// Lookup for a producer snapshot. Publish only the returned value metadata to workers.
		[[nodiscard]] std::optional<Slice> Lookup(SourceKey key) const noexcept;

		/// Check that a worker result still addresses the current resident source and arena.
		[[nodiscard]] bool Validate(const Slice& slice) const noexcept;

		/// Extend previous use before recording any GPU command that consumes the slice.
		[[nodiscard]] bool Touch(const Slice& slice, std::uint64_t submissionSerial) noexcept;

		/// Borrow renderer-owned views and optional IB. All reads require a current slice lease.
		[[nodiscard]] Views Borrow() const noexcept;

		/// Process a source retirement message on the renderer owner. Copies stay quarantined in flight.
		[[nodiscard]] bool Invalidate(SourceKey key) noexcept;
		[[nodiscard]] bool InvalidateAll() noexcept;

		/// Forward a completion from the controller's EVENT retirement ring on this context.
		[[nodiscard]] bool Reclaim(std::uint64_t completedSerial) noexcept;

		/// Release on the renderer owner after cancelling old CPU packets or on device shutdown.
		void Close() noexcept;
		[[nodiscard]] Report Status() const noexcept;

	private:
		struct Buffer
		{
			Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
			Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
		};

		[[nodiscard]] bool Owner() const noexcept;
		[[nodiscard]] ID3D11Buffer* IndexForIa() const noexcept;
		[[nodiscard]] Receipt Note(Admission status, const Slice& slice = {}) noexcept;
		[[nodiscard]] std::optional<Receipt> AdmissionBlock(const SourcePayload& input, std::uint64_t serial,
			const UploadAuthority& authority) noexcept;
		[[nodiscard]] Receipt UploadReady(const SourcePayload& input, const Canonical& data,
			const std::vector<std::uint16_t>& narrow, std::uint64_t serial, const UploadAuthority& authority);
		[[nodiscard]] static bool Create(ID3D11Device* device, Word count, Word stride,
			const char* bufferName, const char* viewName, Buffer& result);
		[[nodiscard]] static bool CreateResidentIndex(ID3D11Device* device, Word count,
			bool shaderReadable, Buffer& result);

		Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
		Buffer positions, indices;
		Microsoft::WRL::ComPtr<ID3D11Buffer> residentIndex;
		std::unique_ptr<Book> book;
		std::unique_ptr<Preparation> preparation;
		Limits caps;
		Report report;
		std::uint64_t epoch{}, arena{};
		DWORD thread{};
		bool busy{};
	};
}
