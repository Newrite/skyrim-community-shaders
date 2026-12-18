#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <nlohmann/json_fwd.hpp>

struct ID3D11DeviceContext;
struct ID3D11Buffer;
struct ID3D11ShaderResourceView;
namespace LabCulling { class Culling; }
namespace RE
{
	class BSGeometry;
	class BSRenderPass;
}

namespace LabIndirect
{
	/// Run from the unconditional post-Present callback. A trial begins on the next frame.
	void BeginFrame() noexcept;
	uint64_t CurrentEpoch() noexcept;
	void InvalidateScene() noexcept;

	/// Called by LodBatches only for a successfully emitted, primary-view opaque packet.
	void ConfirmFullPacket(uint64_t epoch, int lodMode, uint32_t slot, const RE::BSGeometry* geometry,
		uint64_t seenMask, uint64_t fullMask, uint32_t sourceIndexCount) noexcept;

	/// Enclose the primary opaque RenderBatches call on the immediate context.
	class OpaqueScope
	{
	public:
		explicit OpaqueScope(ID3D11DeviceContext*) noexcept;
		~OpaqueScope();
		OpaqueScope(const OpaqueScope&) = delete;
		OpaqueScope& operator=(const OpaqueScope&) = delete;

	private:
		bool entered_ = false;
	};

	// Bounded, observation-only companion to the prepass visibility replay.
	// Snapshot runs at Present, before BeginFrame advances the epoch.
	uint64_t BeginPacketAudit() noexcept;
	uint64_t PacketAuditEpoch(uint64_t id) noexcept;
	bool SnapshotPacketAudit(uint64_t id, uint64_t frame, std::span<uint32_t> submitted) noexcept;
	void EndPacketAudit(uint64_t id) noexcept;

	bool Busy() noexcept;
	bool Active() noexcept;
	bool MayTag() noexcept;
	void TagLighting(const RE::BSRenderPass*) noexcept;
	void CancelTag() noexcept;

	/// Called from the native DrawIndexed hook. A true result means the draw was submitted.
	bool TryDraw(ID3D11DeviceContext*, uint32_t count, uint32_t first, int32_t base) noexcept;

	/// Actions: status, audit, on, off. Trials begin at Present and run for at most 120 frames.
	nlohmann::json Control(const nlohmann::json& args);

	// Separate stage 2 backend. The engine adapter must prove native pass ownership
	// before allowing a subset packet, and must preserve native calls on any failure.
	struct IndexSource
	{
		ID3D11Buffer* nativeIndexBuffer = nullptr;
		std::span<const uint32_t> memberIndexCounts;
	};

	struct ViewToken
	{
		uint64_t epoch = 0, pass = 0;
		bool operator==(const ViewToken&) const = default;
	};

	enum class IndexMode { Compact, NativeSpan };

	class PersistentIndices
	{
	public:
		PersistentIndices();
		~PersistentIndices();
		PersistentIndices(const PersistentIndices&) = delete;
		PersistentIndices& operator=(const PersistentIndices&) = delete;

		/// Compact stores a persistent copy of native R16 ranges. NativeSpan uses
		/// the original IB directly and never allocates either index atlas.
		bool Load(ID3D11DeviceContext*, std::span<const IndexSource>, const wchar_t* shaderPath,
			IndexMode mode = IndexMode::Compact);

		/// Upload the already authorized mask for this exact view/pass and compact all packets.
		/// This operation leaves all context bindings unchanged. An incomplete mask is accepted here
		/// only for a caller that owns the corresponding native source draws and can roll them back.
		bool Prepare(ID3D11DeviceContext*, ViewToken, std::span<const uint64_t> masks) noexcept;
		/// Intersect the native authorization with matching per-member GPU results.
		/// The caller owns a single manifest and must supply unique epoch/pass tokens.
		/// NativeSpan requires a full or zero authorization per packet. Interior
		/// holes stay visible. A zero mask authorizes no replacement at all.
		bool PrepareVisible(ID3D11DeviceContext*, ViewToken, std::span<const uint64_t> masks,
			const LabCulling::Culling&) noexcept;
		void DiscardView(ViewToken) noexcept;

		/// With native material/VB/layout still bound, replace only the matched full packet range.
		/// The original R16 IB is restored after the indirect command. A false return needs native draw.
		bool TryDrawPrepared(ID3D11DeviceContext*, ViewToken, uint32_t slot, uint32_t count,
			uint32_t first, int32_t base) noexcept;

	private:
		bool Dispatch(ID3D11DeviceContext*, ViewToken, std::span<const uint64_t>, ID3D11ShaderResourceView*) noexcept;
		struct Data;
		std::unique_ptr<Data> data_;
	};
}
