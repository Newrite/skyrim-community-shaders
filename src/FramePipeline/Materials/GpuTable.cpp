#include "GpuTable.h"

#include "Utils/D3D.h"

#include <atomic>
#include <limits>

namespace FramePipeline::Materials
{
	namespace
	{
		std::atomic<Serial> nextTable{ 1 };

		Serial NewTableId() noexcept
		{
			auto id = nextTable.load(std::memory_order_relaxed);
			while (id < (std::numeric_limits<Serial>::max)()) {
				if (nextTable.compare_exchange_weak(id, id + 1, std::memory_order_relaxed))
					return id;
			}
			return 0;
		}

		struct Operation
		{
			bool& busy;
			explicit Operation(bool& value) noexcept : busy(value) { busy = true; }
			~Operation() { busy = false; }
		};
	}

	GpuTable::~GpuTable()
	{
		Close();
	}

	bool GpuTable::Initialize(ID3D11Device* device, ID3D11DeviceContext* immediate, Serial deviceEpoch,
		const Limits& limits) noexcept
	{
		if (!device || !immediate || !deviceEpoch || !limits.Valid() || book || busy)
			return false;
		const Operation construction(busy);
		Microsoft::WRL::ComPtr<ID3D11Device> actual;
		immediate->GetDevice(actual.GetAddressOf());
		if (actual.Get() != device || immediate->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE ||
		    device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0)
			return false;
		const auto id = NewTableId();
		if (!id)
			return false;
		try {
			auto incoming = std::make_unique<Book>(deviceEpoch, id, limits);
			D3D11_BUFFER_DESC allocation{};
			allocation.ByteWidth = limits.capacity * static_cast<Word>(sizeof(Constants));
			allocation.Usage = D3D11_USAGE_DEFAULT;
			allocation.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			allocation.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			allocation.StructureByteStride = sizeof(Constants);
			Microsoft::WRL::ComPtr<ID3D11Buffer> data;
			if (FAILED(device->CreateBuffer(&allocation, nullptr, data.GetAddressOf())))
				return false;
			D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
			desc.Format = DXGI_FORMAT_UNKNOWN;
			desc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			desc.Buffer.NumElements = limits.capacity;
			Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> read;
			if (FAILED(device->CreateShaderResourceView(data.Get(), &desc, read.GetAddressOf())))
				return false;
			Util::SetResourceName(data.Get(), "%s", "FramePipeline::Lighting Material Constants");
			Util::SetResourceName(read.Get(), "%s", "FramePipeline::Lighting Material Constants SRV");
			book = std::move(incoming);
			buffer = std::move(data);
			view = std::move(read);
			context = immediate;
			caps = limits;
			thread = GetCurrentThreadId();
			frame = rows = spans = cursor = 0;
			return true;
		} catch (...) {
			return false;
		}
	}

	bool GpuTable::Owner() const noexcept
	{
		return book && thread == GetCurrentThreadId();
	}

	bool GpuTable::BeginFrame(Serial next) noexcept
	{
		if (!Owner() || busy || !next || next < frame)
			return false;
		if (next != frame) {
			frame = next;
			rows = spans = 0;
		}
		return true;
	}

	std::optional<Ref> GpuTable::Intern(const Descriptor& descriptor, Serial submissionSerial) noexcept
	{
		if (!Owner() || busy || !frame)
			return std::nullopt;
		try {
			return book->Intern(descriptor, submissionSerial);
		} catch (...) {
			return std::nullopt;
		}
	}

	bool GpuTable::Matches(Ref ref, const Descriptor& descriptor) const noexcept
	{
		return Owner() && !busy && book->Matches(ref, descriptor);
	}

	bool GpuTable::Touch(Ref ref, Serial submissionSerial) noexcept
	{
		return Owner() && !busy && book->Touch(ref, submissionSerial);
	}

	PublishedDelta GpuTable::Publish(Serial serial, UploadAuthority authority) noexcept
	{
		PublishedDelta result;
		if (!Owner() || busy || !frame || !authority.current || !book->SerialAllowed(serial))
			return result;
		const Operation publication(busy);
		while (rows < caps.rowsPerFrame && spans < caps.spansPerFrame) {
			auto delta = book->NextDirty(cursor, caps.rowsPerFrame - rows);
			if (!delta && cursor)
				delta = book->NextDirty(0, caps.rowsPerFrame - rows);
			if (!delta)
				break;
			const auto values = book->Values(delta, serial);
			if (values.empty() || !authority.current(authority.cookie)) {
				result.authorityLost = true;
				break;
			}
			constexpr auto stride = static_cast<Word>(sizeof(Constants));
			const D3D11_BOX range{ delta.first * stride, 0, 0, (delta.first + delta.count) * stride, 1, 1 };
			context->UpdateSubresource(buffer.Get(), 0, &range, values.data(), 0, 0);
			if (!book->Uploaded(delta, serial)) {
				result.authorityLost = true;
				break;
			}
			rows += delta.count;
			++spans;
			result.rows += delta.count;
			++result.spans;
			cursor = (delta.first + delta.count) % caps.capacity;
		}
		return result;
	}

	ID3D11ShaderResourceView* GpuTable::Borrow() const noexcept
	{
		return Owner() && !busy ? view.Get() : nullptr;
	}

	bool GpuTable::Invalidate(Ref ref) noexcept
	{
		if (!Owner() || busy)
			return false;
		book->Invalidate(ref);
		return true;
	}

	bool GpuTable::InvalidateAll() noexcept
	{
		if (!Owner() || busy)
			return false;
		book->InvalidateAll();
		return true;
	}

	bool GpuTable::Reclaim(Serial serial) noexcept
	{
		return Owner() && !busy && book->Reclaim(serial);
	}

	void GpuTable::Close() noexcept
	{
		if (!Owner() || busy)
			return;
		const Operation closing(busy);
		book.reset();
		view.Reset();
		buffer.Reset();
		context.Reset();
		thread = 0;
	}
}
