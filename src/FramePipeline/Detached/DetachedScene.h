#pragma once

#include <algorithm>
#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace DetachedScene
{
	struct World
	{
		std::uint64_t session{}, epoch{};
		auto operator<=>(const World&) const = default;
		explicit operator bool() const noexcept { return session && epoch; }
	};

	struct Cut
	{
		World world;
		std::uint64_t contentFrame{}, producerSerial{};
		auto operator<=>(const Cut&) const = default;
		explicit operator bool() const noexcept { return world && contentFrame && producerSerial; }
	};

	enum class OwnerKind : std::uint8_t { Persistent, FrameLocal };

	// All generations are assigned by the trusted CPU producer, never reconstructed from addresses.
	struct Owner
	{
		std::uint32_t referenceForm{}, engineHandle{};
		std::uint64_t referenceIncarnation{}, attachmentRevision{}, part{};
		OwnerKind kind{ OwnerKind::Persistent };

		[[nodiscard]] static Owner Local(Cut cut, std::uint64_t ordinal) noexcept
		{
			return { 0, 0, cut.contentFrame, cut.producerSerial, ordinal, OwnerKind::FrameLocal };
		}
		auto operator<=>(const Owner&) const = default;
		explicit operator bool() const noexcept
		{
			if (kind == OwnerKind::FrameLocal)
				return !referenceForm && !engineHandle && referenceIncarnation && attachmentRevision && part;
			return kind == OwnerKind::Persistent && referenceForm && engineHandle && referenceIncarnation && attachmentRevision && part;
		}
	};

	struct Asset
	{
		std::uint64_t catalogId{}, revision{};
		auto operator<=>(const Asset&) const = default;
		explicit operator bool() const noexcept { return catalogId && revision; }
	};

	class Payload
	{
	public:
		using Pin = std::shared_ptr<const Payload>;
		static constexpr std::size_t MaxBytes = 512 * 1024;

		[[nodiscard]] static Pin Copy(Asset asset, std::span<const std::byte> first, std::span<const std::byte> second = {})
		{
			if (!asset || first.empty() || first.size() > MaxBytes || second.size() > MaxBytes - first.size())
				return {};
			return Pin(new Payload(asset, first, second));
		}

		[[nodiscard]] Asset Key() const noexcept { return key_; }
		[[nodiscard]] std::span<const std::byte> Bytes() const noexcept { return bytes_; }

	private:
		Payload(Asset asset, std::span<const std::byte> first, std::span<const std::byte> second) : key_(asset)
		{
			bytes_.reserve(first.size() + second.size());
			bytes_.insert(bytes_.end(), first.begin(), first.end());
			if (!second.empty())
				bytes_.insert(bytes_.end(), second.begin(), second.end());
		}

		Asset key_;
		std::vector<std::byte> bytes_;
	};

	struct Witness
	{
		Cut cut;
		Owner owner;
		Asset asset;
		std::uint64_t poseRevision{};
		auto operator<=>(const Witness&) const = default;
		explicit operator bool() const noexcept { return cut && owner && asset && poseRevision &&
				(owner.kind == OwnerKind::Persistent || (owner.referenceIncarnation == cut.contentFrame &&
					owner.attachmentRevision == cut.producerSerial)); }
	};

	using Transform = std::array<std::uint32_t, 12>;

	struct Row
	{
		Witness source;
		Payload::Pin payload;
		Transform transform;
		std::vector<std::uint32_t> poseWords;
	};

	class Builder;

	class Scene
	{
	public:
		using Pin = std::shared_ptr<const Scene>;

		[[nodiscard]] Cut Key() const noexcept { return cut_; }
		[[nodiscard]] bool Complete() const noexcept { return complete_; }
		[[nodiscard]] std::size_t NamedRows() const noexcept { return rows_.size(); }
		[[nodiscard]] std::size_t RejectedRows() const noexcept { return rejected_; }

		// Returned rows are borrowed until the caller releases its owning scene pin.
		[[nodiscard]] const Row* Find(Owner key) const noexcept
		{
			const auto i = std::lower_bound(rows_.begin(), rows_.end(), key,
				[](const Row& row, Owner value) { return row.source.owner < value; });
			return i != rows_.end() && i->source.owner == key ? &*i : nullptr;
		}

	private:
		friend class Builder;
		Scene(Cut cut, std::vector<Row>&& rows, std::size_t rejected, bool complete) :
			cut_(cut), rows_(std::move(rows)), rejected_(rejected), complete_(complete) {}

		Cut cut_;
		std::vector<Row> rows_;
		std::size_t rejected_{};
		bool complete_{};
	};

	class Builder
	{
	public:
		static constexpr std::size_t MaxRows = 4096;
		static constexpr std::size_t MaxPoseWords = 3072;
		static constexpr std::size_t MaxTotalPoseWords = 512 * 1024;
		static constexpr std::size_t MaxPinnedAssetBytes = 64 * 1024 * 1024;

		explicit Builder(Cut cut, std::size_t assetBudget = MaxPinnedAssetBytes) noexcept :
			cut_(cut), assetBudget_(std::min(assetBudget, MaxPinnedAssetBytes)) {}
		Builder(const Builder&) = delete;
		Builder& operator=(const Builder&) = delete;

		// The engine adapter must supply both witnesses within its protected CPU sample.
		[[nodiscard]] bool Add(Witness before, Witness after, Payload::Pin payload, const Transform& world,
			std::span<const std::uint32_t> pose)
		{
			if (closed_)
				return false;
			if (!before || before != after || before.cut != cut_ || !payload || payload->Key() != before.asset ||
			    rows_.size() == MaxRows || pose.size() > MaxPoseWords || pose.size() > MaxTotalPoseWords - poseWords_) {
				++rejected_;
				return false;
			}
			const auto known = assets_.find(before.asset);
			if (known != assets_.end() && known->second != payload) {
				++rejected_;
				return false;
			}
			if (known == assets_.end()) {
				const auto bytes = payload->Bytes().size();
				if (bytes > assetBudget_ - assetBytes_) {
					++rejected_;
					return false;
				}
				assets_.emplace(before.asset, payload);
				assetBytes_ += bytes;
			}
			hasLocal_ |= before.owner.kind == OwnerKind::FrameLocal;
			rows_.push_back(Row{ before, std::move(payload), world, { pose.begin(), pose.end() } });
			poseWords_ += pose.size();
			return true;
		}

		// No partial seal when the producer itself crossed a world/frame boundary.
		[[nodiscard]] Scene::Pin Seal(Cut current, bool producerCompleted, bool completeEnumeration)
		{
			if (std::exchange(closed_, true))
				return {};
			assets_.clear();
			if (!cut_ || cut_ != current || !producerCompleted) {
				rows_.clear();
				return {};
			}
			std::sort(rows_.begin(), rows_.end(),
				[](const Row& a, const Row& b) { return a.source.owner < b.source.owner; });
			std::size_t kept{};
			for (std::size_t first = 0; first < rows_.size();) {
				std::size_t last = first + 1;
				while (last < rows_.size() && rows_[last].source.owner == rows_[first].source.owner)
					++last;
				if (last == first + 1) {
					if (kept != first)
						rows_[kept] = std::move(rows_[first]);
					++kept;
				} else {
					rejected_ += last - first;
				}
				first = last;
			}
			rows_.resize(kept);
			return Scene::Pin(new Scene(cut_, std::move(rows_), rejected_, completeEnumeration && !rejected_ && !hasLocal_));
		}

	private:
		Cut cut_;
		std::vector<Row> rows_;
		std::map<Asset, Payload::Pin> assets_;
		std::size_t rejected_{}, poseWords_{}, assetBudget_{}, assetBytes_{};
		bool closed_{}, hasLocal_{};
	};

	// A matched row remains alive even if the caller's scene handle or the publisher is retired.
	class RowLease
	{
	public:
		[[nodiscard]] explicit operator bool() const noexcept { return scene_ && row_; }
		[[nodiscard]] const Row* operator->() const noexcept { return scene_ ? row_ : nullptr; }

	private:
		friend class Join;
		RowLease(Scene::Pin scene, const Row* row) : scene_(std::move(scene)), row_(row) {}

		Scene::Pin scene_;
		const Row* row_{};
	};

	class Join
	{
	public:
		[[nodiscard]] static RowLease MatchCurrent(Scene::Pin scene, const Witness& current)
		{
			if (!scene || !current || current.owner.kind != OwnerKind::Persistent || current.cut.world != scene->Key().world ||
			    current.cut.contentFrame < scene->Key().contentFrame)
				return { {}, nullptr };
			const auto* row = scene->Find(current.owner);
			if (!row || row->source.asset != current.asset || row->source.poseRevision != current.poseRevision)
				return { {}, nullptr };
			return { std::move(scene), row };
		}
	};

	// The physical target/presentation domain is separate from all CPU owner identities.
	struct OutputDomain
	{
		std::uint64_t device{}, target{}, route{};
		auto operator<=>(const OutputDomain&) const = default;
		explicit operator bool() const noexcept { return device && target && route; }
	};

	struct Present
	{
		Cut content;
		OutputDomain domain;
		std::uint64_t serial{};
		bool primarySuccess{}, renderedComplete{};
	};

	class History
	{
	public:
		// Single renderer owner. Passing a queued image or even a stale successful
		// Present for different content cannot advance the accepted predecessor.
		[[nodiscard]] bool Commit(Scene::Pin scene, World currentWorld, const Present& presented)
		{
			if (!scene || !scene->Complete() || currentWorld != presented.content.world ||
			    scene->Key() != presented.content || !presented.domain ||
			    !presented.serial || !presented.primarySuccess || !presented.renderedComplete)
				return false;
			if (presented.serial <= stamp_.serial ||
			    (presented.content.world == stamp_.content.world &&
			     presented.content.contentFrame <= stamp_.content.contentFrame))
				return false;
			previous_ = std::move(scene);
			stamp_ = presented;
			return true;
		}

		[[nodiscard]] Scene::Pin Predecessor(Cut current, OutputDomain domain, std::uint64_t nextPresent) const
		{
			if (!previous_ || !current || !domain || stamp_.domain != domain || stamp_.content.world != current.world ||
			    current.contentFrame <= stamp_.content.contentFrame || current.contentFrame - stamp_.content.contentFrame != 1 ||
			    nextPresent <= stamp_.serial || nextPresent - stamp_.serial != 1)
				return {};
			return previous_;
		}

		// If commands modified this history and their scene did not become its
		// accepted Present, the old predecessor metadata is no longer usable.
		void UnpublishedHistoryWrite(OutputDomain domain) noexcept
		{
			if (domain == stamp_.domain)
				Invalidate();
		}

		void Invalidate() noexcept { previous_.reset(); }

	private:
		Scene::Pin previous_;
		Present stamp_{};
	};
}
