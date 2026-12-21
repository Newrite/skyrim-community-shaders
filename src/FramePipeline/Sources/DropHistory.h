#pragma once

#include "SourceData.h"

#include <array>
#include <mutex>

namespace FramePipeline::Sources
{
	/** @brief Diagnostic identity census only. No entry can supply geometry or authorize a draw. */
	enum class DropMatch { Off, Unseen, MeshChanged, BuffersChanged, Single, Shared, ReadFailed };

	struct DropDescription
	{
		std::uintptr_t key{}, vertex{}, index{}, rawVertex{}, rawIndex{};
		Mesh mesh{};
		std::uint32_t refs{};
	};

	// Bounded and intentionally lossy. Keys can be reused by unobserved creators.
	// Keep integers only and never present a historical address as a live object.
	class DropHistory
	{
	public:
		void Retired(DropDescription value) noexcept
		{
			if (!value.key || !value.vertex || !value.index || !value.refs)
				return;
			std::scoped_lock lock(mutex_);
			auto& row = rows_[Slot(value.key)];
			for (auto& prior : row) {
				if (prior.key == value.key) {
					prior = value;
					return;
				}
			}
			for (auto& prior : row) {
				if (!prior.key) {
					prior = value;
					return;
				}
			}
			row[next_++ % row.size()] = value;
		}

		void Created(std::uintptr_t key) noexcept
		{
			if (!key)
				return;
			std::scoped_lock lock(mutex_);
			for (auto& prior : rows_[Slot(key)])
				if (prior.key == key)
					prior = {};
		}

		template <class Read>
		[[nodiscard]] DropMatch Compare(std::uintptr_t key, Mesh mesh, Read read) const noexcept
		{
			if (!key)
				return DropMatch::Unseen;
			DropDescription prior{};
			{
				std::scoped_lock lock(mutex_);
				for (const auto& value : rows_[Slot(key)])
					if (value.key == key)
						prior = value;
			}
			if (!prior.key)
				return DropMatch::Unseen;
			if (prior.mesh != mesh)
				return DropMatch::MeshChanged;
			DropDescription now{};
			if (!read(now))
				return DropMatch::ReadFailed;
			if (now.key != key || now.mesh != mesh || !now.refs || now.vertex != prior.vertex ||
			    now.index != prior.index || now.rawVertex != prior.rawVertex || now.rawIndex != prior.rawIndex)
				return DropMatch::BuffersChanged;
			return prior.refs > 1 ? DropMatch::Shared : DropMatch::Single;
		}

	private:
		static constexpr std::size_t Slot(std::uintptr_t key) noexcept
		{
			return ((key >> 4) ^ (key >> 15) ^ (key >> 26)) & 2047u;
		}

		mutable std::mutex mutex_;
		std::array<std::array<DropDescription, 4>, 2048> rows_{};
		std::size_t next_{};
	};
}
