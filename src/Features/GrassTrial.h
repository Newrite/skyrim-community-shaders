#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string_view>

#include <nlohmann/json.hpp>

class GrassTrial
{
public:
	struct Ticket
	{
		uint64_t id;
		bool enabled;
	};

	Ticket Resolve(bool startupDefault)
	{
		const std::scoped_lock lock(mutex);
		Expire();
		return active ? Ticket{ sequence, requested } : Ticket{ 0, startupDefault };
	}

	void Publish(Ticket ticket, bool effective, uint64_t work = 1)
	{
		if (!ticket.id)
			return;
		const std::scoped_lock lock(mutex);
		if (!active || ticket.id != sequence)
			return;
		++publications[effective];
		workUnits[effective] += work;
	}

	nlohmann::json Control(const nlohmann::json& args, std::string_view command, bool available)
	{
		const std::scoped_lock lock(mutex);
		Expire();
		if (command == "set") {
			if (!available)
				return { { "error", "Loaded feature and startup marker required" } };
			if (active)
				return { { "error", "A grass override is already active" }, { "id", sequence } };
			if ((args.contains("seconds") && (!args["seconds"].is_number_integer() || args["seconds"] < 1 || args["seconds"] > 120)) ||
			    !args.contains("enabled") || !args["enabled"].is_boolean())
				return { { "error", "Expected boolean enabled and seconds in 1..120" } };
			const auto duration = args.value("seconds", 90);
			requested = args["enabled"].get<bool>();
			deadline = Clock::now() + std::chrono::seconds(duration);
			++sequence;
			publications = {};
			workUnits = {};
			active = true;
		} else if (command == "cancel") {
			if (args.value("id", sequence) != sequence)
				return { { "error", "Grass override id changed" }, { "id", sequence } };
			active = false;
		}
		return {
			{ "available", available }, { "id", sequence }, { "active", active }, { "enabled", requested },
			{ "offPublications", publications[0] }, { "onPublications", publications[1] },
			{ "offWork", workUnits[0] }, { "onWork", workUnits[1] }
		};
	}

private:
	using Clock = std::chrono::steady_clock;

	void Expire()
	{
		if (active && Clock::now() >= deadline)
			active = false;
	}

	std::mutex mutex;
	Clock::time_point deadline{};
	uint64_t sequence = 0;
	bool active = false;
	bool requested = false;
	std::array<uint64_t, 2> publications{};
	std::array<uint64_t, 2> workUnits{};
};
