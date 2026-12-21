#pragma once

#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>

namespace ShaderDiskRoot
{
	/** @brief Private, immutable cache namespace for one staged SkyLab launch. */
	[[nodiscard]] inline const std::filesystem::path& Get()
	{
		static const auto path = [] {
			constexpr auto marker = L"Data/SKSE/Plugins/CommunityShaders/GrassTrialPrivateCache.enable";
			std::ifstream stream{ std::filesystem::path(marker), std::ios::binary };
			const auto attrs = ::GetFileAttributesW(marker);
			const auto markerError = attrs == INVALID_FILE_ATTRIBUTES ? ::GetLastError() : ERROR_SUCCESS;
			if (!stream) {
				if (markerError == ERROR_FILE_NOT_FOUND || markerError == ERROR_PATH_NOT_FOUND)
					return std::filesystem::path(L"Data/ShaderCache");
				stl::report_and_fail("GrassTrialPrivateCache: inaccessible startup marker.");
			}
			if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
				stl::report_and_fail("GrassTrialPrivateCache: unexpected marker file type.");

			std::string line;
			std::getline(stream, line);
			constexpr std::string_view prefix = "SkyLab D21 ";
			if (!line.starts_with(prefix) || line.size() > prefix.size() + 28 || !stream.eof())
				stl::report_and_fail("GrassTrialPrivateCache: invalid Stage.ps1 marker contents.");
			const std::string_view label(line.data() + prefix.size(), line.size() - prefix.size());
			if (label.size() < 4 || label[0] != 'L' || label[1] != '9' ||
			    label[2] < '0' || label[2] > '9' || label[3] < '0' || label[3] > '9')
				stl::report_and_fail("GrassTrialPrivateCache: invalid Stage label.");
			for (const auto c : label.substr(4)) {
				if ((c < 'A' || c > 'Z') && (c < 'a' || c > 'z'))
					stl::report_and_fail("GrassTrialPrivateCache: invalid Stage label suffix.");
			}

			auto cacheLabel = std::string(label);
			const auto arm = label.substr(4);
			if (arm == "GrassDiag" || arm == "GrassPerf")
				cacheLabel = std::string(label.substr(0, 4)) + "GrassInline";
			const auto root = std::filesystem::path(L"S:/SkyLab/results/D21/GrassCache") / cacheLabel;
			for (auto current = root; !current.empty();) {
				const auto flags = ::GetFileAttributesW(current.c_str());
				if (flags != INVALID_FILE_ATTRIBUTES) {
					if (!(flags & FILE_ATTRIBUTE_DIRECTORY) || (flags & FILE_ATTRIBUTE_REPARSE_POINT))
						stl::report_and_fail("GrassTrialPrivateCache: non-directory or reparse path.");
				} else {
					const auto pathError = ::GetLastError();
					if (pathError != ERROR_FILE_NOT_FOUND && pathError != ERROR_PATH_NOT_FOUND)
						stl::report_and_fail("GrassTrialPrivateCache: inaccessible physical cache path.");
				}
				auto parent = current.parent_path();
				if (parent == current)
					break;
				current = std::move(parent);
			}
			std::error_code error;
			std::filesystem::create_directories(root, error);
			if (error)
				stl::report_and_fail("GrassTrialPrivateCache: failed to create private cache root.");
			logger::info("[GrassTrialPrivateCache] {}", root.generic_string());
			return root;
		}();
		return path;
	}
}
