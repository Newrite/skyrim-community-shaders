#pragma once

#include "FramePipeline/Session.h"

namespace FramePipeline::Motion
{
	struct Sample
	{
		Serial qpc{}, frame{}, scene{};
		Word cell{};
		bool gameplay{}, attached{}, playerValid{}, cameraValid{}, yawValid{};
		std::array<float, 3> player{}, camera{}, forward{};
		float yaw{};
	};
}
