#pragma once

#include "Globals.h"
#include "Profiler.h"

#include <filesystem>

namespace FramePipeline::PassTiming
{
	inline bool Requested() noexcept
	{
		static const bool requested = [] {
			std::error_code error;
			return REL::Module::get().version() == SKSE::RUNTIME_SSE_1_5_97 &&
			       std::filesystem::is_regular_file(
			           "Data/SKSE/Plugins/CommunityShaders/FramePipelinePassTiming.enable", error);
		}();
		return requested;
	}

	inline bool GBufferSplitRequested() noexcept
	{
		static const bool requested = [] {
			std::error_code error;
			return Requested() && std::filesystem::is_regular_file(
				"Data/SKSE/Plugins/CommunityShaders/FramePipelineGBufferSplit.enable", error);
		}();
		return requested;
	}

	// The optional Grass timer is an existing aggregate inside the main window.
	[[nodiscard]] bool GBufferSplitActive() noexcept;

	// All callers use static names. This path does not open annotations or Tracy zones.
	inline Profiler::DiagnosticToken Begin(const char* label, bool guarded = false) noexcept
	{
		if (!Requested())
			return {};
		return globals::profiler->BeginDiagnosticPass(globals::d3d::context, label, guarded);
	}

	inline void End(Profiler::DiagnosticToken token) noexcept
	{
		if (token)
			globals::profiler->EndDiagnosticPass(token);
	}
}
