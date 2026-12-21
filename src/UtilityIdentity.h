#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

struct ID3D11VertexShader;

namespace UtilityIdentity
{
	inline constexpr std::uint32_t OrdinaryDepthDescriptor = 0x2000;

	struct Snapshot
	{
		std::uint64_t generation{};
		std::uint64_t invalidations{};
		std::uint64_t exactCreations{};
		std::uint64_t unknownCreations{};
		std::uint64_t unavailableCreations{};
		std::uint64_t staleCompletions{};
		std::uint64_t publications{};
		std::uint64_t hits{};
		std::uint64_t noPublishedObject{};
		std::uint64_t differentObject{};
		std::uint64_t nullObject{};
		bool ready{};
	};

	namespace Detail
	{
		// Exact 2000_1EC13FE5.vso container, BSL Utility ordinary depth.
		// SHA-256 f89f1e9217d31aeed1a6847e51996b5d5acb8eacd43a43d5bfd1b252fa6e2e95
		inline constexpr unsigned char original[] = {
#include "UtilityIdentityOriginal.inl"
		};
		static_assert(sizeof(original) == 3168);

		struct State
		{
			std::atomic<ID3D11VertexShader*> current{ nullptr };
			std::atomic<std::uint64_t> generation{ 1 };
			std::atomic<std::uint64_t> invalidations{}, exactCreations{}, unknownCreations{}, unavailableCreations{};
			std::atomic<std::uint64_t> staleCompletions{}, publications{};
			std::atomic<std::uint64_t> hits{}, noPublishedObject{}, differentObject{}, nullObject{};
			std::atomic<bool> diagnostics{};
			// Accessed only by writers holding ShaderCache::vertexShadersMutex.
			std::uint32_t clearing{};
			bool stopped{};
		};
		inline constinit State state;
	}

	// Creator and cache-mutation hooks, never called from a draw.
	[[nodiscard]] inline bool ExactBytecode(const void* bytes, std::size_t count) noexcept
	{
		return bytes && count == sizeof(Detail::original) && std::memcmp(bytes, Detail::original, count) == 0;
	}

	[[nodiscard]] inline std::uint64_t Generation() noexcept
	{
		return Detail::state.generation.load(std::memory_order_acquire);
	}

	// The cache owns the COM reference until after this call. Writers hold
	// vertexShadersMutex across Unpublish, release and replacement publication.
	inline void Unpublish() noexcept
	{
		Detail::state.current.store(nullptr, std::memory_order_release);
	}

	inline void BeginInvalidation() noexcept
	{
		++Detail::state.clearing;
		Unpublish();
		Detail::state.generation.fetch_add(1, std::memory_order_release);
		Detail::state.invalidations.fetch_add(1, std::memory_order_relaxed);
	}

	inline void EndInvalidation() noexcept
	{
		--Detail::state.clearing;
		Detail::state.generation.fetch_add(1, std::memory_order_release);
	}

	inline void Stop() noexcept
	{
		Detail::state.stopped = true;
		Unpublish();
	}

	inline void Publish(std::uint64_t started, ID3D11VertexShader* shader, bool exact) noexcept
	{
		auto& s = Detail::state;
		if (!shader) {
			s.unavailableCreations.fetch_add(1, std::memory_order_relaxed);
		} else if (exact) {
			s.exactCreations.fetch_add(1, std::memory_order_relaxed);
		} else {
			s.unknownCreations.fetch_add(1, std::memory_order_relaxed);
		}
		if (started != s.generation.load(std::memory_order_relaxed) || s.clearing || s.stopped) {
			s.staleCompletions.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		if (shader && exact) {
			s.current.store(shader, std::memory_order_release);
			s.publications.fetch_add(1, std::memory_order_relaxed);
		}
	}

	[[nodiscard]] inline bool Ready() noexcept
	{
		return Detail::state.current.load(std::memory_order_acquire) != nullptr;
	}

	// Call with an owned effective VS from the immediate draw context.
	// No use of the engine wrapper, D3D methods, bytecode, locks or files here.
	[[nodiscard]] inline bool Matches(ID3D11VertexShader* shader) noexcept
	{
		auto& s = Detail::state;
		const auto active = s.current.load(std::memory_order_acquire);
		const bool match = shader && shader == active;
		if (s.diagnostics.load(std::memory_order_relaxed)) {
			auto& counter = !shader ? s.nullObject :
			                !active ? s.noPublishedObject :
			                match ? s.hits :
			                        s.differentObject;
			counter.fetch_add(1, std::memory_order_relaxed);
		}
		return match;
	}

	inline void SetMatchDiagnostics(bool enabled) noexcept
	{
		Detail::state.diagnostics.store(enabled, std::memory_order_relaxed);
	}

	[[nodiscard]] inline Snapshot GetSnapshot() noexcept
	{
		const auto& s = Detail::state;
		return {
			Generation(),
			s.invalidations.load(std::memory_order_relaxed),
			s.exactCreations.load(std::memory_order_relaxed),
			s.unknownCreations.load(std::memory_order_relaxed),
			s.unavailableCreations.load(std::memory_order_relaxed),
			s.staleCompletions.load(std::memory_order_relaxed),
			s.publications.load(std::memory_order_relaxed),
			s.hits.load(std::memory_order_relaxed),
			s.noPublishedObject.load(std::memory_order_relaxed),
			s.differentObject.load(std::memory_order_relaxed),
			s.nullObject.load(std::memory_order_relaxed),
			Ready()
		};
	}
}
