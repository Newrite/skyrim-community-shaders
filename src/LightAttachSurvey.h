#pragma once

#include "Features/LightLimitFix/LightAttachGate.h"

#include <atomic>
#include <nlohmann/json_fwd.hpp>

namespace LightAttachSurvey
{
	enum class Path
	{
		WouldWalk,
		WouldSkip,
		Inactive,
		Loading,
		OtherScene,
		NonPlainLight,
		ChainedTarget,
		Concurrent,
		Count
	};

	struct Call
	{
		std::uint64_t generation{};
		Path path{};
		bool skip{};
		bool audit{};
		LightAttachGate::Decision decision{ LightAttachGate::Decision::Disabled };

		[[nodiscard]] bool Predicted() const noexcept { return path == Path::WouldWalk || path == Path::WouldSkip; }
	};

	struct AttachmentAudit
	{
		enum List { Geometry, Rooms, Portals, SharedNodes, ListCount };

		std::array<std::uint32_t, ListCount> before{};
		std::array<std::uint32_t, ListCount> after{};
		bool clusteredRoutingChanged{};
		bool clusteredMembershipChanged{};
		bool clusteredMembershipIncomplete{};
		bool clusteredLightInputsChanged{};
	};

	extern std::atomic<bool> active;

	[[nodiscard]] Call Begin(Path path, const void* light, std::uint32_t frame,
		const LightAttachGate::Signature& before, bool productionGateEnabled);
	void Complete(Call call, const void* light, std::uint32_t frame, std::uint64_t engineElapsedNs,
		const LightAttachGate::Signature& before, const LightAttachGate::Signature& after, const AttachmentAudit& audit);
	nlohmann::json Control(const nlohmann::json& args);
}
