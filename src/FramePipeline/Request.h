#pragma once

#include "Session.h"
#include <algorithm>
#include <nlohmann/json.hpp>
#include <optional>
#include <string_view>

namespace FramePipeline::Detail
{
	using Json = nlohmann::json;

	/** @brief Never narrow live JSON values before checking their sign and range. */
	template <class U>
	[[nodiscard]] bool Field(const Json& values, const char* name, U& output) noexcept
	{
		auto found = values.find(name);
		if (found == values.end())
			return true;
		if constexpr (std::is_same_v<U, bool>) {
			if (!found->is_boolean())
				return false;
			output = found->get<bool>();
		} else {
			if (!found->is_number_integer() || (!found->is_number_unsigned() && found->get<std::int64_t>() < 0))
				return false;
			const auto raw = found->get<Serial>();
			if (raw > (std::numeric_limits<U>::max)())
				return false;
			output = static_cast<U>(raw);
		}
		return true;
	}

	template <class Enum, std::size_t N>
	[[nodiscard]] bool Choice(const Json& values, const char* name, Enum& target,
		const std::array<const char*, N>& names) noexcept
	{
		auto found = values.find(name);
		if (found == values.end())
			return true;
		if (!found->is_string())
			return false;
		const auto& key = found->get_ref<const std::string&>();
		const auto pos = std::find(names.begin(), names.end(), key);
		if (pos == names.end())
			return false;
		target = static_cast<Enum>(pos - names.begin());
		return true;
	}

	[[nodiscard]] inline std::optional<Options> Parse(const Json& args) noexcept
	{
		static constexpr std::array allowed{ "action", "mode", "path", "packing", "visibility", "seal", "hierarchy",
			"frames", "indexLimit", "scans", "cursor", "proof", "async", "readback", "hoist", "packet", "preview", "prefilter", "hizMinOrdinal", "hizSuffix" };
		if (!args.is_object() || !args.contains("mode"))
			return {};
		for (auto it = args.begin(); it != args.end(); ++it)
			if (std::find(allowed.begin(), allowed.end(), it.key()) == allowed.end())
				return {};

		Options options;
		if (!Choice(args, "mode", options.mode, kModes) || !Choice(args, "path", options.path, kPaths) ||
		    !Choice(args, "packing", options.packing, kPacking) || !Choice(args, "visibility", options.visibility, kCull) ||
		    !Choice(args, "hierarchy", options.hierarchy, Visibility::Hierarchy::names) ||
		    !Choice(args, "seal", options.seal, kSeal) || !Field(args, "frames", options.frames) ||
		    !Field(args, "indexLimit", options.indexLimit) || !Field(args, "scans", options.scans) ||
		    !Field(args, "cursor", options.cursor) || !Field(args, "proof", options.proof) ||
		    !Field(args, "hizMinOrdinal", options.hizMinOrdinal) || !Field(args, "hizSuffix", options.hizSuffix) ||
		    !Field(args, "async", options.background) || !Field(args, "readback", options.readback) ||
		    !Field(args, "hoist", options.hoist) || !Field(args, "packet", options.packet) ||
		    !Field(args, "preview", options.preview) || !Field(args, "prefilter", options.prefilter) ||
		    (args.contains("proof") && !options.proof))
			return {};
		if (options.path == Path::Resident && !args.contains("packing"))
			options.packing = Packing::Typed;
		return options;
	}
}
