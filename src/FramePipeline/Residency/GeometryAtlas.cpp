#include "GeometryAtlas.h"
#include "Preparation.h"

#include "Utils/D3D.h"

#include <atomic>
#include <limits>

namespace FramePipeline::Residency
{
	namespace
	{
		std::atomic_uint64_t nextArena{ 1 };

		std::uint64_t NewArena() noexcept
		{
			auto id = nextArena.load(std::memory_order_relaxed);
			while (id < (std::numeric_limits<std::uint64_t>::max)()) {
				if (nextArena.compare_exchange_weak(id, id + 1, std::memory_order_relaxed))
					return id;
			}
			return 0;
		}

		template <class T>
		void Upload(ID3D11DeviceContext* context, ID3D11Buffer* destination, Word first, const std::vector<T>& data) noexcept
		{
			const UINT begin = static_cast<UINT>(std::size_t{ first } * sizeof(T));
			const UINT end = begin + static_cast<UINT>(data.size() * sizeof(T));
			const D3D11_BOX range{ begin, 0, 0, end, 1, 1 };
			context->UpdateSubresource(destination, 0, &range, data.data(), 0, 0);
		}

		struct Operation
		{
			bool& busy;
			explicit Operation(bool& value) noexcept : busy(value) { busy = true; }
			~Operation() { busy = false; }
		};

		Admission DecodeAdmission(Decode result) noexcept
		{
			switch (result) {
			case Decode::Ready: return Admission::Uploaded;
			case Decode::IndexRange: return Admission::BadIndex;
			case Decode::Position: return Admission::BadPosition;
			default: return Admission::Source;
			}
		}
	}

	Atlas::Atlas() = default;

	Atlas::~Atlas()
	{
		Close();
	}

	bool Atlas::Create(ID3D11Device* device, Word count, Word stride,
		const char* bufferName, const char* viewName, Buffer& result)
	{
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = count * stride;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		desc.StructureByteStride = stride;
		if (FAILED(device->CreateBuffer(&desc, nullptr, result.buffer.GetAddressOf())))
			return false;
		D3D11_SHADER_RESOURCE_VIEW_DESC view{};
		view.Format = DXGI_FORMAT_UNKNOWN;
		view.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		view.Buffer.NumElements = count;
		if (FAILED(device->CreateShaderResourceView(result.buffer.Get(), &view, result.view.GetAddressOf())))
			return false;
		Util::SetResourceName(result.buffer.Get(), "%s", bufferName);
		Util::SetResourceName(result.view.Get(), "%s", viewName);
		return true;
	}

	bool Atlas::CreateResidentIndex(ID3D11Device* device, Word count, bool shaderReadable, Buffer& result)
	{
		constexpr auto format = DXGI_FORMAT_R16_UINT;
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = count * static_cast<UINT>(sizeof(std::uint16_t));
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_INDEX_BUFFER;
		if (shaderReadable) {
			UINT supported{};
			constexpr UINT require = D3D11_FORMAT_SUPPORT_BUFFER | D3D11_FORMAT_SUPPORT_IA_INDEX_BUFFER |
				D3D11_FORMAT_SUPPORT_SHADER_LOAD;
			if (FAILED(device->CheckFormatSupport(format, &supported)) || (supported & require) != require)
				return false;
			desc.BindFlags |= D3D11_BIND_SHADER_RESOURCE;
		}
		if (FAILED(device->CreateBuffer(&desc, nullptr, result.buffer.GetAddressOf())))
			return false;
		Util::SetResourceName(result.buffer.Get(), "%s", "FramePipeline::Atlas Resident R16 Indices");
		if (!shaderReadable)
			return true;
		D3D11_SHADER_RESOURCE_VIEW_DESC view{};
		view.Format = format;
		view.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		view.Buffer.NumElements = count;
		if (FAILED(device->CreateShaderResourceView(result.buffer.Get(), &view, result.view.GetAddressOf())))
			return false;
		Util::SetResourceName(result.view.Get(), "%s", "FramePipeline::Atlas Resident R16 Indices SRV");
		return true;
	}

	bool Atlas::Initialize(ID3D11Device* device, ID3D11DeviceContext* ctx,
		std::uint64_t deviceEpoch, const Limits& limits) noexcept
	{
		if (book || busy || !deviceEpoch || !limits.Valid() || !device || !ctx)
			return false;
		const Operation construction(busy);
		if (ctx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE || device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0)
			return false;
		Microsoft::WRL::ComPtr<ID3D11Device> owner;
		ctx->GetDevice(owner.GetAddressOf());
		if (owner.Get() != device)
			return false;
		const auto arenaId = NewArena();
		if (!arenaId)
			return false;

		try {
			auto next = std::make_unique<Book>(deviceEpoch, arenaId, limits);
			Buffer vertexBuffer, indexBuffer, indexReplica;
			if (!Create(device, limits.positions, static_cast<Word>(sizeof(Position)), "FramePipeline::Atlas Positions",
					"FramePipeline::Atlas Positions SRV", vertexBuffer))
				return false;
			if (limits.indexStorage == IndexStorage::Typed16) {
				if (!CreateResidentIndex(device, limits.indices, true, indexBuffer))
					return false;
			} else {
				if (!Create(device, limits.indices, static_cast<Word>(sizeof(Word)), "FramePipeline::Atlas Local Indices",
						"FramePipeline::Atlas Local Indices SRV", indexBuffer))
					return false;
				if (limits.indexStorage == IndexStorage::Replica16 &&
					!CreateResidentIndex(device, limits.indices, false, indexReplica))
					return false;
			}
			std::unique_ptr<Preparation> worker;
			if (limits.backgroundPreparation) {
				worker = std::make_unique<Preparation>();
				if (!worker->Start(limits.indexStorage))
					return false;
			}
			book = std::move(next);
			positions = std::move(vertexBuffer);
			indices = std::move(indexBuffer);
			residentIndex = std::move(indexReplica.buffer);
			preparation = std::move(worker);
		} catch (...) {
			return false;
		}
		context = ctx;
		epoch = deviceEpoch;
		arena = arenaId;
		caps = limits;
		thread = GetCurrentThreadId();
		report = {};
		return true;
	}

	bool Atlas::Owner() const noexcept
	{
		return book && thread == GetCurrentThreadId();
	}

	ID3D11Buffer* Atlas::IndexForIa() const noexcept
	{
		return caps.indexStorage == IndexStorage::Typed16 ? indices.buffer.Get() : residentIndex.Get();
	}

	bool Atlas::BeginFrame(std::uint64_t frame) noexcept
	{
		if (!Owner() || busy)
			return false;
		const auto previous = report.frame.frame;
		if (!report.frame.Begin(frame))
			return false;
		if (preparation && previous != frame)
			preparation->Expire(frame);
		return true;
	}

	Receipt Atlas::Note(Admission status, const Slice& slice) noexcept
	{
		++report.outcomes[static_cast<std::size_t>(status)];
		return { slice, status };
	}

	std::optional<Receipt> Atlas::AdmissionBlock(const SourcePayload& input, std::uint64_t serial,
		const UploadAuthority& authority) noexcept
	{
		if (!input.Valid() || input.key.deviceEpoch != epoch)
			return Note(Admission::Source);
		if (input.mesh.indexCount > std::min(caps.maxMeshIndices, caps.indices))
			return Note(Admission::Range);
		if (!book->SerialAllowed(serial))
			return Note(Admission::Timeline);
		if (const auto slice = book->Lookup(input.key)) {
			if (*book->SourceMesh(input.key) != input.mesh)
				return Note(Admission::Source);
			return Note(Admission::Existing, *slice);
		}
		if (!authority.current)
			return Note(Admission::Authority);
		return std::nullopt;
	}

	Receipt Atlas::Admit(const SourcePayload& input, std::uint64_t submissionSerial,
		UploadAuthority authority) noexcept
	{
		if (!Owner() || busy)
			return {};
		if (const auto block = AdmissionBlock(input, submissionSerial, authority))
			return *block;
		if (preparation)
			return Note(Admission::Pending);
		if (!report.frame.Scan(caps, input.mesh.Bytes()))
			return Note(Admission::ScanBudget);

		const Operation admit(busy);
		try {
			Canonical data;
			const auto result = BuildCanonical(input, data);
			if (result != Decode::Ready)
				return Note(DecodeAdmission(result));
			std::vector<std::uint16_t> narrow;
			if (IndexForIa() && !BuildResidentIndex16(data, narrow))
				return Note(Admission::BadIndex);
			return UploadReady(input, data, narrow, submissionSerial, authority);
		} catch (...) {
			return Note(Admission::Allocation);
		}
	}

	QueueResult Atlas::Queue(const Sources::Snapshot& source) noexcept
	{
		if (!Owner() || busy)
			return QueueResult::Busy;
		if (!preparation)
			return QueueResult::Disabled;
		if (!source || source->id.deviceEpoch != epoch)
			return QueueResult::Source;
		if (const auto* mesh = book->SourceMesh(source->id))
			return *mesh == source->mesh ? QueueResult::Resident : QueueResult::Source;
		return preparation->Queue(source, report.frame, caps);
	}

	Receipt Atlas::AdmitReady(const Sources::Snapshot& source, std::uint64_t submissionSerial,
		UploadAuthority authority) noexcept
	{
		if (!Owner() || busy)
			return {};
		if (!source)
			return Note(Admission::Source);
		const auto input = SourcePayload::From(*source);
		if (const auto block = AdmissionBlock(input, submissionSerial, authority))
			return *block;
		const auto* ready = preparation ? preparation->Find(source) : nullptr;
		if (!ready)
			return Note(Admission::Pending);
		if (ready->allocationFailed)
			return Note(Admission::Allocation);
		if (ready->decoded != Decode::Ready)
			return Note(DecodeAdmission(ready->decoded));
		const Operation admit(busy);
		try {
			const auto result = UploadReady(input, ready->data, ready->narrow, submissionSerial, authority);
			if (result.status == Admission::Uploaded)
				preparation->Finish(ready);
			return result;
		} catch (...) {
			return Note(Admission::Allocation);
		}
	}

	Receipt Atlas::UploadReady(const SourcePayload& input, const Canonical& data,
		const std::vector<std::uint16_t>& narrow, std::uint64_t serial, const UploadAuthority& authority)
	{
		if (data.positions.size() > caps.positions)
			return Note(Admission::Range);
		const auto totalBytes = data.positions.size() * sizeof(Position) + caps.IndexUploadBytes(data.bound.count);
		if (!report.frame.CanUpload(caps, totalBytes))
			return Note(Admission::UploadBudget);
		auto* const ia = IndexForIa();
		if (ia) {
			if (narrow.size() != IndexStorageCount(data.bound.count, caps.indexStorage))
				return Note(Admission::BadIndex);
			Microsoft::WRL::ComPtr<ID3D11Buffer> bound;
			DXGI_FORMAT format{};
			UINT offset{};
			context->IAGetIndexBuffer(bound.GetAddressOf(), &format, &offset);
			if (bound.Get() == ia)
				return Note(Admission::ResidentIndexBound);
			if (caps.indexStorage == IndexStorage::Typed16) {
				Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> source;
				context->CSGetShaderResources(1, 1, source.GetAddressOf());
				if (source.Get() == indices.view.Get())
					return Note(Admission::ResidentIndexBound);
			}
		}
		if (!authority.current(authority.cookie, input.key))
			return Note(Admission::Authority);
		const auto slice = book->Add(input.key, input.mesh, data, serial);
		if (!slice)
			return Note(Admission::Capacity);

		// Native owner only. The worker never changes pipeline state or touches the D3D context.
		Upload(context.Get(), positions.buffer.Get(), slice->positionBase, data.positions);
		if (caps.indexStorage != IndexStorage::Typed16)
			Upload(context.Get(), indices.buffer.Get(), slice->bound.first, data.indices);
		if (ia)
			Upload(context.Get(), ia, slice->bound.first, narrow);
		report.frame.uploadBytes += totalBytes;
		return Note(Admission::Uploaded, *slice);
	}

	std::optional<Slice> Atlas::Lookup(SourceKey key) const noexcept
	{
		return Owner() && !busy ? book->Lookup(key) : std::nullopt;
	}

	bool Atlas::Validate(const Slice& slice) const noexcept
	{
		return Owner() && !busy && book->Validate(slice);
	}

	bool Atlas::Touch(const Slice& slice, std::uint64_t submissionSerial) noexcept
	{
		return Owner() && !busy && book->Touch(slice, submissionSerial);
	}

	Views Atlas::Borrow() const noexcept
	{
		if (!Owner() || busy)
			return {};
		return { positions.view.Get(), indices.view.Get(), caps.positions, caps.indices, arena, IndexForIa(), caps.indexStorage };
	}

	bool Atlas::Invalidate(SourceKey key) noexcept
	{
		if (!Owner() || busy)
			return false;
		book->Invalidate(key);
		if (preparation)
			preparation->Cancel(key);
		return true;
	}

	bool Atlas::InvalidateAll() noexcept
	{
		if (!Owner() || busy)
			return false;
		book->InvalidateAll();
		if (preparation)
			preparation->CancelAll();
		return true;
	}

	bool Atlas::Reclaim(std::uint64_t completedSerial) noexcept
	{
		return Owner() && !busy && book->Reclaim(completedSerial);
	}

	void Atlas::Close() noexcept
	{
		if (!Owner() || busy)
			return;
		const Operation closing(busy);
		report.inventory = book->Status();
		preparation.reset();
		book.reset();
		positions = {};
		indices = {};
		residentIndex.Reset();
		context.Reset();
		arena = epoch = 0;
	}

	Report Atlas::Status() const noexcept
	{
		if (thread != GetCurrentThreadId())
			return {};
		auto snapshot = report;
		if (book)
			snapshot.inventory = book->Status();
		return snapshot;
	}
}
