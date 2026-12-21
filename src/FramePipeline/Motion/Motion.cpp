#include "Motion.h"
#include "Recording.h"

#include "RE/Skyrim.h"

#include <Windows.h>
#include <nlohmann/json.hpp>

#include <cmath>
#include <limits>
#include <memory>
#include <mutex>

namespace FramePipeline::Motion
{
	namespace
	{
		using Json = nlohmann::json;
		constexpr Word kDefaultDuration = 60;
		constexpr Word kDefaultSamples = 16384;
		constexpr Word kMaxSamples = 32768;
		constexpr Word kDefaultPage = 128;
		constexpr Word kMaxPage = 256;
		constexpr Serial kReadTtl = 300;

		std::mutex controls;
		std::atomic<std::shared_ptr<Recording>> recording;
		std::atomic<Serial> activeId{};
		Serial nextId{};

		Serial Clock() noexcept
		{
			LARGE_INTEGER qpc{};
			return QueryPerformanceCounter(&qpc) && qpc.QuadPart > 0 ? static_cast<Serial>(qpc.QuadPart) : 0;
		}

		Serial Frequency() noexcept
		{
			LARGE_INTEGER hz{};
			return QueryPerformanceFrequency(&hz) && hz.QuadPart > 0 ? static_cast<Serial>(hz.QuadPart) : 0;
		}

		const char* ReasonName(Reason reason) noexcept
		{
			switch (reason) {
			case Reason::Requested: return "requested";
			case Reason::Duration: return "duration";
			case Reason::Capacity: return "capacity";
			default: return "";
			}
		}

		void ClearActive(const Recording& current) noexcept
		{
			if (current.Stopped()) {
				auto expected = current.id;
				(void)activeId.compare_exchange_strong(expected, 0, std::memory_order_release, std::memory_order_relaxed);
			}
		}

		bool ReadInteger(const Json& args, const char* field, Serial& value) noexcept
		{
			const auto found = args.find(field);
			if (found == args.end())
				return false;
			if (found->is_number_unsigned()) {
				value = found->get<Serial>();
				return true;
			}
			if (!found->is_number_integer())
				return false;
			const auto signedValue = found->get<std::int64_t>();
			if (signedValue < 0)
				return false;
			value = static_cast<Serial>(signedValue);
			return true;
		}

		bool OptionalInteger(const Json& args, const char* field, Serial& value) noexcept
		{
			return !args.contains(field) || ReadInteger(args, field, value);
		}

		Json Error(const char* explanation) { return { { "error", explanation } }; }

		Json Fields()
		{
			Json out = Json::array();
			for (const auto& field : counters)
				out.push_back(field.name);
			return out;
		}

		Json Summary(const Recording& current)
		{
			const auto stopped = current.Stopped();
			const auto reason = current.StopReason();
			return {
				{ "id", current.id }, { "state", stopped ? "stopped" : (reason == Reason::None ? "recording" : "stopping") },
				{ "reason", ReasonName(reason) }, { "samples", current.Count() }, { "rejected", current.Rejected() },
				{ "qpc_frequency", current.frequency }, { "start_qpc", current.start }, { "stop_qpc", current.End() },
				{ "duration_seconds", current.duration }, { "max_samples", current.limit }, { "ttl_seconds", kReadTtl },
				{ "counter_fields", Fields() }, { "orientation_axis", "cameraRootY" }
			};
		}

		Json Encode(const Row& row)
		{
			const auto& sample = row.sample;
			return {
				{ "qpc", sample.qpc }, { "frame", sample.frame }, { "scene", sample.scene },
				{ "cell", sample.cell ? Json(sample.cell) : Json(nullptr) },
				{ "gameplay", sample.gameplay }, { "attached", sample.attached },
				{ "player", sample.playerValid ? Json(sample.player) : Json(nullptr) },
				{ "camera", sample.cameraValid ? Json(sample.camera) : Json(nullptr) },
				{ "forward", sample.cameraValid ? Json(sample.forward) : Json(nullptr) },
				{ "yaw", sample.yawValid ? Json(sample.yaw) : Json(nullptr) },
				{ "trial", row.trial ? Json(row.trial) : Json(nullptr) },
				{ "delta", row.deltaValid ? Json(row.delta) : Json(nullptr) }
			};
		}

		std::array<float, 3> Vector(const RE::NiPoint3& value) noexcept
		{
			return { value.x, value.y, value.z };
		}

		bool Finite(const std::array<float, 3>& value) noexcept
		{
			return std::isfinite(value[0]) && std::isfinite(value[1]) && std::isfinite(value[2]);
		}
	}

	bool Active() noexcept { return activeId.load(std::memory_order_acquire) != 0; }

	Sample ReadSample(Serial qpc, Serial frame, Serial scene, bool gameplay) noexcept
	{
		Sample out;
		out.qpc = qpc;
		out.frame = frame;
		out.scene = scene;
		out.gameplay = gameplay;
		if (!gameplay)
			return out;
		const auto* const player = RE::PlayerCharacter::GetSingleton();
		const auto* const cell = player ? player->GetParentCell() : nullptr;
		if (!cell || !player->Get3D())
			return out;
		out.cell = cell->GetFormID();
		out.player = Vector(player->GetPosition());
		out.playerValid = Finite(out.player);
		const auto* const camera = RE::PlayerCamera::GetSingleton();
		if (!camera || !camera->currentState || !camera->cameraRoot)
			return out;
		const auto& world = camera->cameraRoot->world;
		out.camera = Vector(world.translate);
		// The third-person camera root follows actor axes (+Y forward, +X right).
		out.forward = { world.rotate.entry[0][1], world.rotate.entry[1][1], world.rotate.entry[2][1] };
		const auto norm = out.forward[0] * out.forward[0] + out.forward[1] * out.forward[1] + out.forward[2] * out.forward[2];
		out.cameraValid = Finite(out.camera) && Finite(out.forward) && norm > 0.9f && norm < 1.1f;
		RE::NiPoint3 euler;
		if (out.cameraValid && world.rotate.ToEulerAnglesXYZ(euler) && std::isfinite(euler.z)) {
			out.yaw = euler.z;
			out.yawValid = true;
		}
		out.attached = out.cameraValid && out.playerValid && camera->IsInThirdPerson() &&
		               !camera->IsInFreeCameraMode() && camera->cameraTarget.get().get() == player;
		return out;
	}

	void Frame(const Sample& sample, Serial trialId, const Counts* cumulative) noexcept
	{
		if (!Active())
			return;
		if (const auto current = recording.load(std::memory_order_acquire)) {
			current->Append(sample, trialId, cumulative);
			ClearActive(*current);
		}
	}

	Json Control(const Json& args)
	{
		if (!args.is_object() || (args.contains("action") && !args.at("action").is_string()))
			return Error("Expected an object with a string action");
		const auto action = args.value("action", "status");
		const auto now = Clock();
		if (!now)
			return Error("QPC unavailable");
		const std::scoped_lock lock(controls);
		auto current = recording.load(std::memory_order_acquire);
		if (current) {
			current->Refresh(now);
			ClearActive(*current);
			const auto end = current->End();
			if (end && now >= end && now - end >= current->frequency * kReadTtl) {
				recording.store({}, std::memory_order_release);
				current.reset();
			}
		}
		if (action == "status")
			return current ? Summary(*current) : Json{ { "state", "idle" }, { "samples", 0 } };
		if (action == "start") {
			if (current && !current->Stopped())
				return Error("A motion recording is already active");
			Serial seconds = kDefaultDuration, capacity = kDefaultSamples;
			if (!OptionalInteger(args, "duration_seconds", seconds) || !seconds || seconds > kDefaultDuration ||
			    !OptionalInteger(args, "max_samples", capacity) || !capacity || capacity > kMaxSamples)
				return Error("Expected duration_seconds in 1..60 and max_samples in 1..32768");
			const auto hz = Frequency();
			if (!hz || hz > (std::numeric_limits<Serial>::max)() / kReadTtl ||
			    nextId == (std::numeric_limits<Serial>::max)())
				return Error("Motion clock or recording identity unavailable");
			try {
				auto next = std::make_shared<Recording>(++nextId, now, hz, static_cast<Word>(seconds), static_cast<Word>(capacity));
				auto out = Summary(*next);
				recording.store(next, std::memory_order_release);
				activeId.store(next->id, std::memory_order_release);
				return out;
			} catch (...) {
				return Error("Unable to allocate bounded motion recording");
			}
		}
		if (action != "stop" && action != "read")
			return Error("Expected start, status, stop or read");
		Serial id{};
		if (!current || !ReadInteger(args, "id", id) || !id || id != current->id)
			return Error("Expected current motion recording id");
		if (action == "stop") {
			current->Stop(Reason::Requested, now);
			ClearActive(*current);
			return Summary(*current);
		}
		if (!current->Stopped())
			return Error("Stop the motion recording before reading pages");
		Serial offset = 0, limit = kDefaultPage;
		const auto total = current->Count();
		if (!OptionalInteger(args, "offset", offset) || offset > total ||
		    !OptionalInteger(args, "limit", limit) || !limit || limit > kMaxPage)
			return Error("Expected offset within the stopped recording and limit in 1..256");
		const auto end = (std::min)(offset + limit, static_cast<Serial>(total));
		auto out = Summary(*current);
		auto rows = Json::array();
		for (auto i = offset; i < end; ++i)
			rows.push_back(Encode(current->Read(static_cast<Word>(i))));
		out["rows"] = std::move(rows);
		out["offset"] = offset;
		out["next"] = end < total ? Json(end) : Json(nullptr);
		out["total"] = total;
		return out;
	}
}
