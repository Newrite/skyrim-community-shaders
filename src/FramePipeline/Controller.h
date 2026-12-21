#pragma once

#include "Session.h"
#include <mutex>
#include <optional>

namespace FramePipeline
{
	/** @brief Serialize finite requests and publish value-only snapshots. Never call D3D under this lock. */
	template <class Snapshot>
	class Controller
	{
	public:
		struct Status
		{
			Snapshot report;
			bool queued{}, rendering{}, active{}, terminal{};
		};

		Controller(std::atomic<Serial>& activeId, std::atomic_bool& failed) noexcept :
			active(activeId), terminal(failed) {}

		// Owner and DevBench can observe retried starts. Only the assigned ID may stop the current arm.
		[[nodiscard]] const char* Start(Options options, Serial now, Serial world, Status& result) noexcept
		{
			std::scoped_lock lock(mutex);
			Expire(now);
			if (terminal.load() || rendering || queued || active.load())
				return "Need an idle healthy controller";
			options.id = lastId + 1;
			options.expires = now + 180000;
			if (!options.Valid() || !world || options.expires <= now)
				return "Invalid trial settings";
			if (options.mode == Mode::Pilot &&
			    (published.proof != options.proof || !published.verified || world != published.stamp.scene ||
			     !options.SameVariant(published.options)))
				return "Verify this variant and scene first";
			lastId = options.id;
			published = {};
			published.options = options;
			published.stamp.scene = world;
			published.reason = "queued";
			active.store(lastId, std::memory_order_release);
			queued = true;
			result = Read();
			return nullptr;
		}

		[[nodiscard]] bool Stop(Serial id, Status& result) noexcept
		{
			std::scoped_lock lock(mutex);
			if (!id || id != lastId)
				return false;
			if (active.exchange(0)) {
				queued = false;
				published.reason = "stopped";
				published.proof = 0;
			}
			result = Read();
			return true;
		}

		[[nodiscard]] Status Get(Serial now) noexcept
		{
			std::scoped_lock lock(mutex);
			Expire(now);
			return Read();
		}

		/** @brief Only the renderer may take a request. A concurrent stop cannot release its resources. */
		[[nodiscard]] std::optional<Options> Take(Serial now, Serial world) noexcept
		{
			std::scoped_lock lock(mutex);
			Expire(now);
			if (!queued)
				return {};
			queued = false;
			if (terminal.load() || world != published.stamp.scene || !active.load()) {
				active.store(0);
				published.reason = "sceneChange";
				return {};
			}
			rendering = true;
			return published.options;
		}

		void Publish(const Snapshot& value, bool finished) noexcept
		{
			std::scoped_lock lock(mutex);
			if (rendering && value.options.id == lastId) {
				published = value;
				if (finished) {
					rendering = false;
					active.store(0, std::memory_order_release);
				}
			}
		}

	private:
		[[nodiscard]] Status Read() const noexcept
		{
			return { published, queued, rendering, active.load() != 0, terminal.load() };
		}

		void Expire(Serial now) noexcept
		{
			if (queued && now >= published.options.expires) {
				active.store(0);
				queued = false;
				published.reason = "deadline";
			}
		}

		std::mutex mutex;
		std::atomic<Serial>& active;
		std::atomic_bool& terminal;
		Snapshot published{};
		Serial lastId{};
		bool queued{}, rendering{};
	};
}
