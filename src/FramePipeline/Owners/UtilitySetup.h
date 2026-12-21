#pragma once

#include <array>
#include <cstdint>

namespace FramePipeline::Owners
{
	using Address = std::uintptr_t;
	using Stamp = std::uint64_t;
	using Word = std::uint32_t;
	inline constexpr Address SetupReturn = 0x130892F;
	inline constexpr Address DispatchReturn = 0x1308937;
	inline constexpr Word OpaqueDepth = 0x2000;

	struct Owner
	{
		Address pass{}, successor{}, shader{}, property{}, geometry{};
		Word passFlags{}, renderFlags{}, ordinal{};
		bool operator==(const Owner&) const = default;
	};

	struct Inputs
	{
		std::array<Word, 13> transform{};
		std::array<Word, 3> origin{};
		Word mxcsr{};
		bool operator==(const Inputs&) const = default;
	};

	struct Binding
	{
		Address context{}, resource{}, vertexShader{};
		Word firstConstant{}, numConstants{};
		bool operator==(const Binding&) const = default;
	};

	// Receipts are scoped to one owner bucket on its render thread. A producer
	// must advance write/bind stamps for all admitted paths, including restores.
	// Provider authority includes live bytes/targets, native branch, ordinary
	// null PS, World-only consumer coverage and absence of observers of pData.
	struct State
	{
		Owner owner{};
		Inputs inputs{};
		Binding binding{};
		Address setupReturn{}, nativeGroup{}, nativeBuffer{};
		Word utilityFlags{};
		Stamp bucket{}, provider{}, writes{}, binds{};
	};

	// A stock anchor requires verified successful Map, exact World store,
	// Unmap, whole VS b2 bind, one indexed draw and an original restore. The
	// saved State describes the binding after the restore.
	struct NativeReceipt
	{
		State state{};
		Word mxcsrAfterSetup{};
		bool setupUploaded{}, oneDraw{}, restored{};
	};

	/** @brief Keep one live stock anchor and consider its one ordered successor. */
	class RepeatedWorld
	{
	public:
		void Seed(const NativeReceipt& receipt) noexcept
		{
			anchor = {};
			const auto& state = receipt.state;
			if (receipt.setupUploaded && receipt.oneDraw && receipt.restored &&
			    Valid(state) && state.inputs.mxcsr == receipt.mxcsrAfterSetup && state.owner.successor)
				anchor = state;
		}

		/** @brief Consume the anchor even when the predicted owner's setup goes stock. */
		[[nodiscard]] bool Skip(const Owner& predicted, const State& current) noexcept
		{
			const auto previous = anchor;
			anchor = {};
			if (!Valid(previous) || !Valid(current) || predicted != current.owner)
				return false;
			return previous.owner.successor == current.owner.pass &&
			       previous.owner.ordinal < current.owner.ordinal &&
			       current.owner.ordinal - previous.owner.ordinal == 1 &&
			       previous.owner.shader == current.owner.shader &&
			       previous.bucket == current.bucket && previous.provider == current.provider &&
			       previous.writes == current.writes && previous.binds == current.binds &&
			       previous.nativeGroup == current.nativeGroup &&
			       previous.binding == current.binding && previous.inputs == current.inputs;
		}

		void Reset() noexcept { anchor = {}; }

	private:
		[[nodiscard]] static bool Valid(const State& state) noexcept
		{
			return state.setupReturn == SetupReturn && state.utilityFlags == OpaqueDepth &&
			       state.bucket && state.provider && state.writes && state.binds &&
			       state.owner.ordinal && state.owner.pass && state.owner.shader &&
			       state.owner.property && state.owner.geometry &&
			       state.binding.context && state.binding.resource && state.binding.vertexShader &&
			       state.nativeGroup && state.nativeBuffer == state.binding.resource &&
			       state.binding.firstConstant == 0 && state.binding.numConstants >= 5 &&
			       (state.inputs.mxcsr & 0x1F80) == 0x1F80;
		}

		State anchor{};
	};

	// The native 130892F..1308932 gap has no intervening call/store. Capture
	// all arguments for the exact saved vslot6 predecessor while in the
	// wrapper, then resolve before 1307160. The installed caller and dispatch
	// seam must be exclusive, synchronous, and proven before entering.
	struct DeferredSetup
	{
		using Invoke = void (*)(const DeferredSetup&) noexcept;
		State state{};
		Address predecessor{};
		Invoke stock{};

		/** @brief Admit only tickets produced under the verified two-seam authority. */
		[[nodiscard]] bool Ready() const noexcept
		{
			return stock && predecessor && state.setupReturn == SetupReturn &&
			       state.utilityFlags == OpaqueDepth && state.bucket && state.provider &&
			       state.writes && state.binds && state.nativeGroup && state.nativeBuffer &&
			       state.owner.ordinal && state.owner.pass && state.owner.shader &&
			       state.owner.geometry && state.owner.property && state.binding.context;
		}
	};

	struct DispatchProof
	{
		State state{};
		Stamp preparedUpload{};
		// Prepared stock-consumable binding, plus continuous authority through
		// the original draw/restore and a certified final native b2 state.
		Stamp continuation{};
		// False permits only effects the stock setup repairs at this seam.
		// An implementation must not submit a draw or mutate other state.
		using Commit = bool (*)(const DispatchProof&) noexcept;
		Commit commit{};
	};

	enum class DispatchResult
	{
		Unowned, Stock, Prepared
	};

	/** @brief Resolve one exact deferred stock setup at the pre-dispatch seam. */
	[[nodiscard]] inline DispatchResult Resolve(DeferredSetup& pending, Address dispatchReturn,
		const State& live, const DispatchProof& replacement) noexcept
	{
		const auto& initial = pending.state;
		if (!pending.Ready() || dispatchReturn != DispatchReturn ||
		    initial.bucket != live.bucket || initial.owner.pass != live.owner.pass ||
		    initial.owner.ordinal != live.owner.ordinal)
			return DispatchResult::Unowned;

		const auto& prepared = replacement.state;
		const bool replace = replacement.preparedUpload && replacement.continuation && replacement.commit &&
		    live.utilityFlags == OpaqueDepth &&
		    prepared.utilityFlags == OpaqueDepth && live.setupReturn == SetupReturn && prepared.setupReturn == SetupReturn &&
		    initial.nativeGroup == live.nativeGroup && live.nativeGroup == prepared.nativeGroup &&
		    initial.nativeBuffer == live.nativeBuffer && live.nativeBuffer == prepared.nativeBuffer &&
		    initial.provider == live.provider && live.provider == prepared.provider &&
		    initial.owner == live.owner && live.owner == prepared.owner &&
		    initial.inputs == live.inputs && live.inputs == prepared.inputs &&
		    initial.binding == live.binding && live.binding == prepared.binding &&
		    initial.writes == live.writes && live.writes == prepared.writes &&
		    initial.binds == live.binds && live.binds == prepared.binds &&
		    live.bucket == prepared.bucket;
		const auto deferred = pending;
		pending = {};
		if (!replace || !replacement.commit(replacement)) {
			deferred.stock(deferred);
			return DispatchResult::Stock;
		}
		return DispatchResult::Prepared;
	}
}
