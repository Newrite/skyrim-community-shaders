#pragma once

#include "Pipeline.h"
#include "PacketBridge.h"
#include "Controller.h"
#include "Visibility/ArgumentProbe.h"
#include "Session.h"
#include "Publication.h"
#include "GpuPage.h"
#include "Owners/UtilityPreview.h"
#include "Parity/Probe.h"
#include "Sources/StaticSources.h"
#include "Transport/ResidentPage.h"
#include "UtilityTrial/Bindings.h"
#include "UtilityQueryObserver.h"

#include <optional>

namespace FramePipeline::Detail
{
	using Exchange = Publication<SceneSnapshot, ScenePlan, PrepareScene>;
	using Record = UtilityWorldCapture::Pending;
	using Binding = UtilityTrial::Binding;
	using Guard = UtilityQueryObserver::DrawGuard;
	using Microsoft::WRL::ComPtr;
	inline constexpr Word kMaxProofs = 128;

	struct HierarchyReport
	{
		Visibility::Hierarchy::Mode actual{};
		Serial attempts{}, tested{}, prepared{}, availableOwners{}, availableIndices{}, allocationFailures{};
		Serial readbacks{}, culledPackets{}, residentPackets{}, retainedPackets{};
	};

	struct PageCpuReport
	{
		Serial sliceChecks{}, reusedChecks{}, borrowedPages{}, borrowedRows{};
		bool enabled{};
	};

	struct SetupSieveReport
	{
		Serial skippedSetups{}, matchedNative{}, budgetCandidates{}, budgetSlots{};
		bool enabled{};
	};

	struct Report
	{
		Options options;
		Counts totals;
		SetupSieveReport setupSieve;
		PageCpuReport pageCpu;
		DetachedUtility::Report detached;
		UtilityTrial::BindingReuseReport bindingReuse;
		SceneGeneration stamp;
		Exchange::Statistics jobs;
		Timeline::Counters retirement;
		RetirementTelemetry::Counters overlap;
		Residency::Report atlas;
		Parity::Report parity;
		Visibility::ArgumentReport arguments;
		Owners::PreviewCounts preview;
		Owners::BeforeObserve::Counts before;
		Owners::BeforeObserve::TargetCounts before202B;
		PacketStatistics packet;
		const char* owners{ "idle" };
		const char* reason{ "idle" };
		Serial proof{}, tickHz{};
		Word verified{}, next{}, visibilityStatus{}, pyramidReason{};
		std::array<Serial, static_cast<std::size_t>(UtilityTrial::Result::Count)> binding{};
		std::array<Serial, static_cast<std::size_t>(Parity::Reason::FramePressure) + 1> rejected{};
		std::array<Serial, static_cast<std::size_t>(CommandStatus::LostAfterIssue) + 1> commands{};
		HierarchyReport roots;
	};

	Controller<Report>& Requests() noexcept;

	/** @brief Verification pins native identities along with the exact source and atlas generation. */
	struct Proof
	{
		Binding original;
		Slice slice;
		[[nodiscard]] bool Matches(const Binding& binding, const Slice& candidate) const noexcept
		{
			return slice == candidate && original.Same(binding);
		}
	};

	struct Resources
	{
		ComPtr<ID3D11DeviceContext1> context;
		ComPtr<ID3D11Device> device;
		Residency::Atlas atlas;
		std::unique_ptr<Parity::NativeReplay> packetReplay;
		GpuPool pool;
		Transport::ResidentKernels resident;
		Hoist::Kernels hoist;
		std::unique_ptr<Visibility::Hierarchy::Programs> hierarchy;
		std::unique_ptr<Visibility::ArgumentProbe> arguments;
		std::array<Transport::ResidentPage, Timeline::kSlots> alternatives;
		std::array<bool, Timeline::kSlots> allocated{};
		Visibility::DepthPyramid pyramid;
		Visibility::Extent pyramidExtent{};
		Options config;
		Serial epoch{};

		[[nodiscard]] bool Initialize(const Options&, ID3D11DeviceContext*, Serial deviceEpoch);
	};

	struct SuffixDraw
	{
		Record record;
		Binding binding;
		Sources::Snapshot source;
		Sources::DrawWitness witness;
		Word ordinal{}, index{};
	};

	struct SuffixCut
	{
		Visibility::SuffixKey key;
		Visibility::Viewport viewport;
		Serial camera{};
		ComPtr<ID3D11DepthStencilView> depth;
		ComPtr<ID3D11RasterizerState> raster;
	};

	struct Trial
	{
		/** A single render owner drives all non-atomic fields. */
		Report output;
		std::unique_ptr<Exchange> worker;
		std::unique_ptr<Resources> resources;
		std::unique_ptr<PageUpload> upload;
		Exchange::WriteLease writer;
		Exchange::ReadLease reader;
		Timeline::Ticket ticket;
		UtilityTrial::BindingWidths bindingWidths;
		Parity::Probe oracle;
		PacketBridge packetBridge;
		utility_oracle::FullTarget::Cadence fullTargetCadence;
		Proof pending;
		std::array<Proof, kMaxProofs> proofs{};
		SetupBufferFilter setupFilter;
		Word proofCount{};
		// Owner-thread only. One-based chains keep zero initialization empty.
		std::array<Word, 256> proofHeads{};
		std::array<Word, kMaxProofs> proofNext{};
		[[nodiscard]] static Word ProofSlot(Sources::SourceId source) noexcept
		{
			return static_cast<Word>(source.serial & 255u);
		}
		[[nodiscard]] const Proof* FindSourceProof(Sources::SourceId source) const noexcept;
		Options certified;
		SceneGeneration scene;
		Scan scan;
		SuffixCut suffixCut;
		std::optional<SuffixDraw> suffixDraw;
		GpuPage* page{};
		Transport::ResidentPage* alternative{};
		Serial depthEpoch{}, selectedCamera{}, serial{}, paritySeek{};
		Word ordinal{}, eligibleIndex{};
		DWORD owner{};
		bool started{}, failed{}, pendingParity{}, capturing{}, busy{}, privateState{}, prepared{}, attempted{};
		bool closed{}, submitted{}, ranDepth{}, pageIndependent{}, pendingArguments{};
		[[nodiscard]] const Options& Settings() const noexcept { return output.options; }
		[[nodiscard]] bool Active() const noexcept;
		[[nodiscard]] bool Initialize(const Options&, Serial frame, Serial world);
		void DiscardProofs() noexcept;
		void Abort(const char* reason) noexcept;
		void OpenDepth(Serial epoch);
		void CloseDepth(Serial epoch) noexcept;
		void SealCpu(bool keep) noexcept;
		void Poll(Serial frame);
		void PollArguments(Serial frame) noexcept;
		bool pendingHierarchyArguments{};
		void Finish(Serial frame, bool healthy);
		void Reset() noexcept;
		[[nodiscard]] bool Process(const Record*, ID3D11DeviceContext*, OriginalDraw, bool exclusive, Word& suffix, Word setupNegative);
		[[nodiscard]] bool SuffixScopeCurrent() const noexcept;
		[[nodiscard]] bool ForwardSuffix(Word ordinal, ID3D11DeviceContext*, OriginalDraw, UINT, UINT, INT) noexcept;
		[[nodiscard]] bool HasProof(const Binding&, const Slice&) const noexcept;
	};

	/** @brief One current physical owner. Pointers stay on this stack, never in the worker snapshot. */
	struct Authority
	{
		Trial& trial;
		Guard& guard;
		OriginalDraw original;
		const Record& record;
		const Binding& binding;
		const Sources::Snapshot& source;
		Sources::DrawWitness witness;
		Serial camera;
		Word index{ kMissing };
		const Parity::PrivateDraw* target{};
		bool preparationRepaired{};

		enum class Capability { Atlas, Replay };
		[[nodiscard]] bool Current(Capability capability = Capability::Atlas) const noexcept;
		[[nodiscard]] DrawScope Scope() noexcept;
		[[nodiscard]] bool RepairLease() const noexcept;
		[[nodiscard]] bool ForwardAfterRepair(const char* recovered, const char* failed) noexcept;
		[[nodiscard]] Hoist::PageOption HoistInput() const noexcept;
		void InspectArguments(Word flags, const Visibility::ViewStamp&) noexcept;
		[[nodiscard]] CommandResult Draw() noexcept;
		[[nodiscard]] bool Prepare(const RenderProxy& current);
		[[nodiscard]] bool Verify(const RenderProxy& current);
		[[nodiscard]] bool Pilot(const RenderProxy& current) noexcept;
		[[nodiscard]] bool PopulateVisibility(VisibilityInput&, Visibility::PyramidReceipt&);
		static bool Recheck(void*, ID3D11DeviceContext*, OriginalDraw) noexcept;
		static Parity::Result PrivateCommand(void*, const Parity::PrivateDraw&) noexcept;
	};

	extern std::atomic<Serial> active;
	extern std::atomic<Serial> generation;
	extern std::atomic_bool terminal;

	struct Measure
	{
		Serial& accumulated;
		LARGE_INTEGER start{};
		explicit Measure(Serial& dest) noexcept : accumulated(dest) { QueryPerformanceCounter(&start); }
		~Measure()
		{
			LARGE_INTEGER end{};
			QueryPerformanceCounter(&end);
			accumulated += end.QuadPart - start.QuadPart;
		}
	};
}
