#pragma once

#include "RigidPlan.h"
#include "FramePipeline/Publication.h"

#include <algorithm>
#include <limits>
#include <memory>

namespace FramePipeline::Lighting::SceneIndex
{
	inline constexpr Word kRows = 1024;
	inline constexpr Word kSlots = 4096;
	inline constexpr Word kProbes = 16;
	inline constexpr Serial kKeepFrames = 8;
	static_assert((kSlots & (kSlots - 1)) == 0 && kProbes <= kSlots);
	using Matrix = std::array<Word, 12>;

	struct Generation
	{
		Serial scene{}, device{}, sources{}, context{};
		friend bool operator==(const Generation&, const Generation&) = default;
		[[nodiscard]] bool Valid() const noexcept { return scene && device && sources && context; }
	};

	// A value-equivalent placement, not a reference or a visibility owner.
	struct Placement
	{
		Residency::SourceKey source;
		Transform absolute{};
		Word technique{}, rawTechnique{}, renderFlags{};
		friend bool operator==(const Placement&, const Placement&) = default;
	};

	struct Surface
	{
		std::array<Word, 18> scalarBits{};
		bool alphaTestRequest{};
		friend bool operator==(const Surface&, const Surface&) = default;
	};

	struct Observation
	{
		Placement place;
		Surface surface;
		Translation origin{};
		Word controls{}, ordinal{};
	};

	struct Snapshot
	{
		Generation generation;
		Serial frame{};
		Word count{};
		std::array<Observation, kRows> rows;

		void Begin(Generation value, Serial physicalFrame) noexcept
		{
			generation = value;
			frame = physicalFrame;
			count = 0;
		}

		[[nodiscard]] bool Append(const Observation& row) noexcept
		{
			if (count >= rows.size() || !row.ordinal || (count && rows[count - 1].ordinal >= row.ordinal))
				return false;
			rows[count++] = row;
			return true;
		}
	};

	enum class Change : std::uint8_t { Seen, Added, SurfaceChanged, Resolved, Ambiguous };
	struct Delta
	{
		Placement place;
		Surface surface;
		Serial handle{};
		Change change{};
	};

	struct Projection
	{
		Matrix current{};
		Serial handle{};
		Word ordinal{};
		Change change{};
	};

	// Only observations from this frame are projected. Consumers must not use a
	// missing row or a retained handle as evidence about today's visibility.
	struct Result
	{
		Generation generation;
		Serial frame{};
		Word count{}, changed{}, retired{}, basisHits{}, rejected{}, saturated{}, ambiguous{};
		bool reset{};
		std::array<Projection, kRows> rows;
		std::array<Delta, kRows> updates;
		std::array<Serial, kSlots> expired;
	};
	static_assert(std::is_trivially_copyable_v<Snapshot> && std::is_trivially_copyable_v<Result>);

	class Database
	{
		struct Entry
		{
			Placement place;
			Surface surface;
			Matrix basis{};
			Serial handle{};
			Word controls{}, resultIndex{}, updateIndex{ kMissing };
			bool ambiguous{};
		};

	public:
		[[nodiscard]] bool Build(const Snapshot& input, Result& output, const std::atomic_bool& stop) noexcept
		{
			if (!input.frame || !input.generation.Valid() || input.count > input.rows.size() || input.frame <= lastFrame)
				return false;
			output.generation = input.generation;
			output.frame = input.frame;
			output.count = output.changed = output.retired = output.basisHits = output.rejected = output.saturated = output.ambiguous = 0;
			output.reset = refresh || scope != input.generation;
			if (output.reset) {
				seen.fill(0);
				refresh = false;
				scope = input.generation;
			}
			lastFrame = input.frame;
			for (Word i = 0; i < seen.size(); ++i) {
				if (seen[i] && lastFrame - seen[i] > kKeepFrames) {
					output.expired[output.retired++] = entries[i].handle;
					seen[i] = 0;
				}
			}
			for (Word i = 0; i < input.count; ++i) {
				if (((i & 31u) == 0 && stop.load(std::memory_order_relaxed)) ||
				    (i && input.rows[i - 1].ordinal >= input.rows[i].ordinal)) {
					refresh = true;
					return false;
				}
				Add(input.rows[i], output);
			}
			if (stop.load(std::memory_order_relaxed)) {
				refresh = true;
				return false;
			}
			return true;
		}

	private:
		[[nodiscard]] static bool Ordinary(Word word) noexcept
		{
			const auto magnitude = word & 0x7fffffffu;
			return !magnitude || (magnitude >= 0x00800000u && magnitude < 0x7f800000u);
		}

		[[nodiscard]] static Word Home(const Placement& place) noexcept
		{
			auto hash = place.source.serial * 0x9E3779B185EBCA87ull ^ place.source.deviceEpoch;
			for (const auto word : place.absolute)
				hash = std::rotl(hash ^ word, 23) * 0x9E3779B185EBCA87ull;
			hash ^= std::rotl(static_cast<Serial>(place.technique) << 32 | place.rawTechnique, 13) ^ place.renderFlags;
			return static_cast<Word>(hash ^ hash >> 32) & (kSlots - 1);
		}

		[[nodiscard]] static bool Project(const Observation& row, Matrix& basis, Matrix& current, bool hit) noexcept
		{
			if ((row.controls & 0x1f80u) != 0x1f80u || (row.controls & ~0xffc0u) ||
			    !std::ranges::all_of(row.origin, Ordinary))
				return false;
			const struct FpScope
			{
				unsigned previous;
				~FpScope() { _mm_setcsr(previous); }
			} restore{ _mm_getcsr() };
			_mm_setcsr(row.controls);
			if (!hit) {
				std::array<float, 12> packed;
				constexpr std::array<float, 3> zero{};
				if (!SetupGeometryPack::TryPack(packed.data(), row.place.absolute.data(), zero.data()))
					return false;
				basis = std::bit_cast<Matrix>(packed);
			}
			current = basis;
			for (Word i = 0; i < 3; ++i) {
				const auto a = _mm_set_ss(std::bit_cast<float>(row.place.absolute[9 + i]));
				const auto b = _mm_set_ss(std::bit_cast<float>(row.origin[i]));
				current[i * 4 + 3] = std::bit_cast<Word>(_mm_cvtss_f32(_mm_sub_ss(a, b)));
			}
			return std::ranges::all_of(current, Ordinary);
		}

		void Add(const Observation& row, Result& output) noexcept
		{
			if (!row.ordinal || !row.place.source || row.place.source.deviceEpoch != scope.sources ||
			    !std::ranges::all_of(row.place.absolute, Ordinary)) {
				++output.rejected;
				return;
			}
			const auto home = Home(row.place);
			auto reusable = kMissing;
			auto match = kMissing;
			for (Word step = 0; step < kProbes; ++step) {
				const auto slot = (home + step) & (kSlots - 1);
				if (!seen[slot]) {
					if (reusable == kMissing)
						reusable = slot;
				} else if (entries[slot].place == row.place) {
					match = slot;
					break;
				}
			}
			const auto slot = match != kMissing ? match : reusable;
			if (slot == kMissing || (match == kMissing && nextHandle == (std::numeric_limits<Serial>::max)())) {
				++output.saturated;
				return;
			}
			auto& entry = entries[slot];
			if (seen[slot] == lastFrame) {
				if (!entry.ambiguous) {
					output.rows[entry.resultIndex].change = Change::Ambiguous;
					if (entry.updateIndex != kMissing)
						output.updates[entry.updateIndex].change = Change::Ambiguous;
					else
						output.updates[output.changed++] = { entry.place, entry.surface, entry.handle, Change::Ambiguous };
					entry.ambiguous = true;
					++output.ambiguous;
				}
				return;
			}
			const bool basisHit = match != kMissing && entry.controls == row.controls;
			Matrix basis = basisHit ? entry.basis : Matrix{};
			Matrix current;
			if (!Project(row, basis, current, basisHit)) {
				++output.rejected;
				return;
			}
			output.basisHits += basisHit;
			Change change = Change::Seen;
			if (match == kMissing)
				change = Change::Added;
			else if (entry.surface != row.surface)
				change = Change::SurfaceChanged;
			else if (entry.ambiguous)
				change = Change::Resolved;
			const auto handle = match == kMissing ? ++nextHandle : entry.handle;
			auto update = kMissing;
			if (change != Change::Seen) {
				update = output.changed++;
				output.updates[update] = { row.place, row.surface, handle, change };
			}
			if (change != Change::Seen || !basisHit)
				entry = { row.place, row.surface, basis, handle, row.controls, output.count, update, false };
			else {
				entry.resultIndex = output.count;
				entry.updateIndex = update;
			}
			seen[slot] = lastFrame;
			output.rows[output.count++] = { current, handle, row.ordinal, change };
		}

		std::array<Serial, kSlots> seen{};
		std::array<Entry, kSlots> entries{};
		Generation scope{};
		Serial lastFrame{}, nextHandle{};
		bool refresh{};
	};

	struct Prepare
	{
		std::unique_ptr<Database> database{ std::make_unique<Database>() };
		[[nodiscard]] bool operator()(const Snapshot& in, Result& out, const std::atomic_bool& stop) noexcept
		{
			return database->Build(in, out, stop);
		}
	};

	using Exchange = Publication<Snapshot, Result, Prepare>;

	struct Status
	{
		Serial worlds{}, observations{}, sealed{}, ready{}, missingSource{}, noSlot{};
		Serial added{}, materialChanges{}, basisHits{}, retired{}, ambiguous{}, rejected{}, saturated{}, resets{};
		Serial setupLimit{}, scanned{}, setupCapped{}, rowCapped{}, tailObservations{};
	};
	[[nodiscard]] Status ReadStatus() noexcept;
}
