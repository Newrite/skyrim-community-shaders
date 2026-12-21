#include "UtilityTrial.h"
#include "Bindings.h"
#include "UtilityQueryObserver.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string_view>

namespace UtilityTrial
{
	namespace
	{
		namespace Query = UtilityQueryObserver;
		namespace Probe = utility_oracle;
		namespace World = UtilityWorldCapture;
		using Json = nlohmann::json;

		struct Report
		{
			Limit limit{};
			Counters stats{};
			std::uint32_t frames{}, seek{}, cursor{};
			std::uint64_t required{}, proof{};
			bool draining{};
			std::uint32_t waitForQuery{};
			const char* reason{ "idle" };
			Probe::Report last{};
			std::array<std::uint64_t, static_cast<std::size_t>(Probe::Reason::Candidate) + 1> rejected{};
		};

		struct Local
		{
			Resources gpu;
			Probe::Probe oracle;
			Report state;
			Window range;
			Binding key;
			std::uint64_t serial{};
			bool busy{};
			bool scratch{};
			bool ready{};
			bool inFrame{};
		};

		std::mutex guard;
		Report published;
		DWORD renderTid{};
		bool pendingFrame{};
		std::atomic<std::uint64_t> active{};
		std::atomic<bool> failed{};
		thread_local Local local;

		[[nodiscard]] bool Active() noexcept
		{
			const auto& s = local.state;
			return local.ready && !failed.load() &&
			       s.limit.Active(active.load(std::memory_order_acquire), GetTickCount64(), s.frames);
		}

		void Fail(const char* reason) noexcept
		{
			local.state.reason = reason;
			local.state.proof = 0;
			failed.store(true);
			active.store(0);
		}

		// Recheck only shared inputs. Probing temporarily changes OM and VS.
		struct Scope
		{
			Query::DrawGuard& owner;
			const Record& record;
			const Binding& binding;
			std::uint64_t frameEpoch;

			static bool Recheck(void* cookie, Context* ctx, Native original) noexcept
			{
				const auto& scope = *static_cast<const Scope*>(cookie);
				const auto& b = scope.binding;
				const auto& p = scope.record;
				return Active() && local.busy && p.context == ctx && World::ContextMatches(ctx) && World::Current(p) &&
				       p.depthEpoch == World::thread.depthEpoch && p.depthEpoch &&
				       b.shaderEpoch == UtilityIdentity::Generation() && UtilityIdentity::Matches(b.vs.Get()) &&
				       scope.frameEpoch == UtilityFrame::Epoch() && UtilityFrame::Matches(ctx, b.frame.Get()) &&
				       scope.owner.Recheck(original);
			}
		};

		// Never record a placeholder as an equivalent draw. An empty crop is
		// inconclusive even when its clear values agree exactly.
		void ReadResult(Context* context) noexcept
		{
			auto& s = local.state;
			if (!s.draining)
				return;
			const auto route = Query::Read();
			if (route.phase == Query::Phase::Certified && route.activeQueries &&
				local.serial - s.last.ticket.lastSuccessfulPresent <= s.last.ticket.readbackPresents) {
				++s.waitForQuery;
				return;
			}
			Query::DrawGuard owner(local.gpu.extended.Get());
			if (!owner.Safe() || !owner.Recheck() || !UtilityFrame::Stable(context)) {
				Fail("readbackProvider");
				return;
			}
			local.oracle.Poll(context, local.serial);
			if (!owner.Recheck() || !UtilityFrame::Stable(context) || failed.load()) {
				Fail("readbackChanged");
				return;
			}
			s.last = local.oracle.Status();
			auto& t = s.stats;
			switch (s.last.phase) {
			case Probe::Phase::AwaitingReadback:
				return;
			case Probe::Phase::Verified:
				if (s.last.ticket.token == s.limit.id && s.last.pixels.nativeCovered >= s.last.ticket.minCovered &&
					!s.last.pixels.coverageMismatches && !s.last.pixels.depthMismatches &&
					!s.last.pixels.stencilMismatches && !s.last.pixels.stencilChanged &&
					local.key.shaderEpoch == UtilityIdentity::Generation() && UtilityIdentity::Matches(local.key.vs.Get())) {
					++t.passed;
					s.proof = s.limit.id;
					s.reason = "verified";
					active.store(0);
					break;
				}
				++t.failed;
				Fail("invalidProof");
				break;
			case Probe::Phase::NoCoverage:
				++t.empty;
				local.key = {};
				break;
			default:
				++t.failed;
				Fail("depthMismatchOrReadback");
				break;
			}
			t.changedPixels += s.last.pixels.nativeCovered;
			t.differingPixels += s.last.pixels.depthMismatches;
			s.draining = false;
		}

		[[nodiscard]] Result Compare(Scope& scope, Native native, bool& consumed) noexcept
		{
			auto& s = local.state;
			auto& g = local.gpu;
			auto* ctx = scope.record.context;
			auto& stats = s.stats;
			const auto ticket = Probe::Ticket{ s.limit.id, local.serial, scope.record.depthEpoch,
				local.serial, 256, static_cast<UINT>((s.cursor + stats.submitted) % Probe::kCursorCount) };
			if (!local.oracle.Arm(ctx, ticket)) {
				s.last = local.oracle.Status();
				Fail("oracleArm");
				return Result::Allocation;
			}
			const Probe::Lease lease{ local.serial, scope.record.depthEpoch, scope.binding.vs.Get(),
				scope.binding.depth.Get(), native, Scope::Recheck, &scope };
			if (!Scope::Recheck(&scope, ctx, native)) {
				local.oracle.Cancel();
				return Result::Stale;
			}
			local.scratch = true;
			const bool submitted = local.oracle.TryCompare(ctx, g.variant.Get(), g.view.Get(), scope.binding.count, lease);
			local.scratch = false;
			s.last = local.oracle.Status();
			// A terminal restoration fault invalidates this entire run. Never
			// send an additional game draw to a possibly private target.
			if (s.last.reason == Probe::Reason::RestoreMismatch || !Bound(ctx, scope.binding.vs.Get(), nullptr)) {
				consumed = true;
				++stats.skipped;
				Fail("oracleRestore");
				return Result::Restore;
			}
			if (!scope.owner.Recheck(native) || s.last.reason == Probe::Reason::RestoreRecovered) {
				Fail("oracleOwnerOrRestore");
				return Result::Restore;
			}
			if (!submitted) {
				if (s.last.privateDraws || s.last.phase == Probe::Phase::Failed)
					Fail("oracleFailed");
				local.oracle.Cancel();
				return Result::OracleReject;
			}
			++stats.submitted;
			s.draining = true;
			local.key = scope.binding;
			return Result::OraclePending;
		}

		// Only the saved slot-12 target may issue the original indexed draw.
		// Always restore the original shader and empty t63 before leaving.
		[[nodiscard]] Result Pilot(Scope& scope, Native native, bool& consumed) noexcept
		{
			auto& s = local.state;
			const auto& g = local.gpu;
			auto* ctx = scope.record.context;
			if (!EligiblePilot(s.required, s.proof, local.key.Same(scope.binding),
				    Bound(ctx, scope.binding.vs.Get(), nullptr), Scope::Recheck(&scope, ctx, native), false))
				return Result::MissingProof;
			local.scratch = true;
			ID3D11ShaderResourceView* srv = g.view.Get();
			ctx->VSSetShaderResources(slot, 1, &srv);
			ctx->VSSetShader(g.variant.Get(), nullptr, 0);
			if (Bound(ctx, g.variant.Get(), srv) && Scope::Recheck(&scope, ctx, native)) {
				native(ctx, scope.binding.count, 0, 0);
				consumed = true;
				++s.stats.invoked;
			}
			// A refused setter can poison later native draws. Keep nested entry
			// guarded through both verification reads and invalidate the trial
			// even if a single retry succeeds. Never repeat the indexed draw.
			const auto restore = [&]() noexcept {
				ctx->VSSetShader(scope.binding.vs.Get(), nullptr, 0);
				ID3D11ShaderResourceView* empty = nullptr;
				ctx->VSSetShaderResources(slot, 1, &empty);
				return Bound(ctx, scope.binding.vs.Get(), nullptr);
			};
			if (!restore()) {
				const bool recovered = restore();
				local.scratch = false;
				if (!recovered && !consumed) {
					++s.stats.skipped;
					consumed = true;
				}
				Fail(recovered ? "pilotRestoreRecovered" : "pilotRestore");
				return Result::Restore;
			}
			local.scratch = false;
			++s.stats.restored;
			if (!consumed) {
				Fail("pilotBind");
				return Result::Bind;
			}
			if (!scope.owner.Recheck(native))
				Fail("postDrawOwner");
			return Result::Changed;
		}

		[[nodiscard]] Result Evaluate(const Record& p, Native native, bool& consumed) noexcept
		{
			auto& s = local.state;
			auto& t = s.stats;
			auto& g = local.gpu;
			auto& window = local.range;
			const bool pilot = s.limit.mode == Mode::Pilot;
			if (!Finite(p.words))
				return Result::NonFinite;
			if (pilot) {
				if (p.vertexBuffer != local.key.vertex.Get() || p.indexBuffer != local.key.index.Get() ||
					p.indexCount != local.key.count) {
					++t.proofMiss;
					return Result::MissingProof;
				}
				++t.proofMesh;
			}
			++t.opportunities;
			if (!window.Inspect(s.limit.scans) || window.touched || s.draining)
				return Result::Budget;
			if (!g.extended || g.extended.Get() != p.context || g.device.Get() != globals::d3d::device)
				return Result::Context;
			if (!native || Query::Read().phase != Query::Phase::Certified)
				return Result::Transport;

			Query::DrawGuard owner(g.extended.Get());
			if (!owner.Safe() || !owner.Recheck(native))
				return Result::Query;
			if (!World::Current(p))
				return Result::Stale;
			++t.guarded;
			const auto frameEpoch = UtilityFrame::Epoch();
			Binding b;
			++t.checks;
			const auto result = b.Inspect(g.extended.Get(), p);
			if (result != Result::Ready)
				return result;
			const auto domain = Probe::Inspect(p.context, b.vs.Get(), b.depth.Get(), b.count);
			if (domain != Probe::Reason::None) {
				const auto index = static_cast<std::size_t>(domain);
				if (index < s.rejected.size())
					++s.rejected[index];
				return Result::Unsupported;
			}
			Scope scope{ owner, p, b, frameEpoch };
			if (!Scope::Recheck(&scope, p.context, native))
				return Result::Stale;
			++t.eligible;
			if (!s.limit.CanSubmit())
				return Result::Ready;
			if (pilot && !local.key.Same(b))
				return Result::Identity;
			window.touched = true;
			if (!g.variant || !g.buffer || !g.view)
				return Result::Allocation;
			// A private structured buffer with one whole, finite World record.
			// No deferred state, CPU reads of mapped writes or copies from b2.
			p.context->UpdateSubresource(g.buffer.Get(), 0, nullptr, p.words.data(), 0, 0);
			++t.uploaded;
			if (!Scope::Recheck(&scope, p.context, native))
				return Result::Expired;
			return pilot ? Pilot(scope, native, consumed) : Compare(scope, native, consumed);
		}

		void Cancel(bool dropProof) noexcept
		{
			local.oracle.Cancel();
			local.state.draining = false;
			local.ready = false;
			if (dropProof) {
				local.key = {};
				local.state.proof = 0;
				local.gpu = {};
			}
		}

		bool Initialize(Context* ctx) noexcept
		{
			auto& s = local.state;
			if (!s.limit.UsesDevice())
				return true;
			if (!local.gpu.Attach(ctx))
				return false;
			if (s.limit.CanSubmit()) {
				if (!Query::Recheck(local.gpu.extended.Get()) || !local.gpu.Prepare())
					return false;
				if (s.limit.mode == Mode::Pilot &&
					(!local.key.vs || s.required != s.proof || !UtilityIdentity::Matches(local.key.vs.Get()) ||
					 local.key.shaderEpoch != UtilityIdentity::Generation()))
					return false;
			}
			return true;
		}
	}

	bool Indexed(Context* ctx, const void* returnPC, UINT count, UINT first, INT base, Native original, bool exclusive, std::uint32_t& suffix) noexcept
	{
		if (!World::Enabled() || !World::thread.depthEpoch)
			return false;
		if (local.busy) {
			local.state.stats.Note(Result::Reentered);
			Fail("nestedIndexed");
			if (local.scratch)
				++local.state.stats.skipped;
			return local.scratch;
		}
		const bool pending = World::thread.sequence.step == World::Step::Pending;
		const auto setupNegative = World::TakeSetupNegative(ctx, returnPC, count, first, base);
		const auto record = World::Take(ctx, returnPC, count, first, base);
		if (FramePipeline::Requested())
			return FramePipeline::Indexed(record ? &*record : nullptr, ctx, original, exclusive, suffix, setupNegative);
		if (!Active())
			return false;
		auto& s = local.state;
		auto& t = s.stats;
		++t.depthDraws;
		t.pending += pending;
		if (!World::PC(returnPC, World::kDraw)) {
			t.Note(Result::Caller);
			return false;
		}
		++t.ordinary;
		if (!record) {
			t.Note(Result::Capture);
			return false;
		}
		++t.captured;
		if (!exclusive) {
			t.Note(Result::Competing);
			return false;
		}
		if (!s.limit.UsesDevice()) {
			if (s.limit.mode == Mode::Survey && Finite(record->words))
				++t.opportunities;
			return false;
		}
		local.busy = true;
		bool consumed = false;
		const auto result = Evaluate(*record, original, consumed);
		local.busy = false;
		t.Note(result);
		return consumed;
	}

	bool CaptureDepth() noexcept
	{
		return active.load(std::memory_order_acquire) && local.ready;
	}

	void Frame(bool gameplay, bool healthy)
	{
		// Control rejects legacy starts for the life of a FramePipeline process.
		if (FramePipeline::Requested() || !World::Enabled())
			return;
		// A callback during verification must not attempt to take the same
		// mutex or release any resource owned by the outer transaction.
		if (local.busy || local.inFrame) {
			Fail("nestedPresent");
			return;
		}
		struct Boundary
		{
			Boundary() { local.inFrame = true; }
			~Boundary() { local.inFrame = false; }
		} boundary;
		std::scoped_lock lock(guard);
		const auto tid = GetCurrentThreadId();
		if (renderTid && renderTid != tid) {
			if (active.load() || published.proof || pendingFrame) {
				failed.store(true);
				active.store(0);
				published.proof = 0;
				published.reason = "presentOwner";
			}
			return;
		}
		if (!healthy || !gameplay) {
			active.store(0);
			Cancel(true);
			pendingFrame = false;
			published.proof = 0;
			published.draining = false;
			published.reason = !healthy ? "present" : "menu";
			return;
		}
		if (!pendingFrame && !active.load()) {
			if (published.proof && (!UtilityIdentity::Matches(local.key.vs.Get()) ||
				UtilityIdentity::Generation() != local.key.shaderEpoch ||
				globals::d3d::context != local.gpu.extended.Get())) {
				Cancel(true);
				published.proof = 0;
				published.reason = "proofExpired";
			}
			return;
		}
		renderTid = tid;
		++local.serial;
		auto* ctx = globals::d3d::context;
		auto& s = local.state;
		if (pendingFrame) {
			const bool searched = local.ready;
			local.ready = false;
			if (s.frames < s.limit.frames)
				++s.frames;
			if (searched) {
				if (local.range.touched && s.limit.mode == Mode::Pilot)
					local.range.Restart(0);
				else
					local.range.Advance();
			}
			s.seek = local.range.offset;
			if (failed.load()) {
				active.store(0);
			} else if (!active.load()) {
				s.reason = published.reason;
			} else if (GetTickCount64() >= s.limit.deadline) {
				active.store(0);
				s.reason = "deadline";
			} else if (s.draining) {
				if (ctx != local.gpu.extended.Get())
					Fail("readbackAuthority");
				else
					ReadResult(ctx);
			}
			if (active.load() && s.frames >= s.limit.frames && !s.draining) {
				s.reason = "complete";
				active.store(0);
			}
			if (!active.load()) {
				Cancel(!s.proof || failed.load());
				published = s;
				pendingFrame = false;
				return;
			}
		} else {
			if (GetTickCount64() >= published.limit.deadline) {
				active.store(0);
				published.reason = "deadline";
				return;
			}
			if (published.limit.CanSubmit()) {
				const auto q = Query::Read();
				if (q.phase == Query::Phase::Certified && q.activeQueries) {
					if (++published.waitForQuery > 12) {
						active.store(0);
						published.reason = "queryTimeout";
					} else {
						published.reason = "waitingForQuery";
					}
					return;
				}
			}
			if (published.limit.mode != Mode::Pilot)
				Cancel(true);
			s = published;
			s.reason = "running";
			if (s.limit.mode != Mode::Pilot)
				s.proof = 0;
			local.range.Restart(s.limit.start);
			if (!Initialize(ctx)) {
				Cancel(true);
				active.store(0);
				published.proof = 0;
				published.reason = "noAuthorityOrResources";
				return;
			}
		}
		pendingFrame = true;
		local.ready = !s.draining && s.frames < s.limit.frames;
		published = s;
	}

	Json Control(const Json& args)
	{
		if (!args.is_object() || (args.contains("action") && !args.at("action").is_string()))
			return { { "error", "Expected string action" } };
		const auto action = args.value("action", "status");
		Report s;
		bool running{}, broken{}, pending{};
		{
			std::scoped_lock lock(guard);
			const auto now = GetTickCount64();
			if (active.load() && now >= published.limit.deadline) {
				active.store(0);
				published.reason = "deadline";
			}
			if (action == "start") {
				if (FramePipeline::Requested())
					return { { "error", "The frame pipeline owns the Utility capture in this process" } };
				if (!World::Enabled() || failed.load() || active.load() || pendingFrame)
					return { { "error", "Need an installed, healthy, idle Utility trial" } };
				if (!args.contains("mode") || !args.at("mode").is_string())
					return { { "error", "Expected mode" } };
				const auto mode = args.at("mode").get<std::string>();
				const auto it = std::find(modes.begin(), modes.end(), mode);
				if (it == modes.end())
					return { { "error", "Unknown mode" } };
				const auto valid = [&](const char* name, unsigned low, unsigned high) {
					return !args.contains(name) || (args.at(name).is_number_integer() &&
						args.at(name) >= low && args.at(name) <= high);
				};
				if (!valid("frames", 1, 900) || !valid("scans", 1, 128) || !valid("seek", 0, 100000) ||
					!valid("cursor", 0, Probe::kCursorCount - 1))
					return { { "error", "Expected 1..900 frames, 1..128 scans, seek 0..100000 and cursor 0..8" } };
				Limit limit{ published.limit.id + 1, now + 90000, static_cast<Mode>(it - modes.begin()),
					args.value("frames", 120u), args.value("scans", 16u), args.value("seek", 0u) };
				const bool pilot = limit.mode == Mode::Pilot;
				if (pilot && (!published.proof || !args.contains("proof") || !args.at("proof").is_number_integer() ||
					args.at("proof") != published.proof))
					return { { "error", "Pilot requires the id of a nonempty matching depth comparison" } };
				const auto proof = pilot ? published.proof : 0;
				published = {};
				published.limit = limit;
				published.proof = published.required = proof;
				published.cursor = args.value("cursor", 0u);
				published.reason = "queued";
				active.store(limit.id);
			} else if (action == "stop") {
				if (!args.contains("id") || !args.at("id").is_number_integer() || args.at("id") != published.limit.id)
					return { { "error", "Expected current trial id" } };
				if (active.exchange(0))
					published.reason = "stop";
			} else if (action != "status")
				return { { "error", "Expected status, start or stop" } };
			s = published;
			running = active.load() != 0;
			pending = pendingFrame;
			broken = failed.load();
		}

		Json outcomes = Json::object(), denials = Json::object(), domain = Json::object();
		for (std::size_t n = 0; n < labels.size(); ++n)
			outcomes[labels[n]] = s.stats.counts[n];
		const auto q = Query::Read();
		for (std::size_t n = 0; n < q.denials.size(); ++n)
			if (q.denials[n])
				denials[Query::ReasonName(static_cast<Query::Denial>(n))] = q.denials[n];
		for (std::size_t n = 0; n < s.rejected.size(); ++n)
			if (s.rejected[n])
				domain[Probe::Name(static_cast<Probe::Reason>(n))] = s.rejected[n];
		const auto vs = UtilityIdentity::GetSnapshot();
		const auto& t = s.stats;
		const auto& r = s.last;
		return {
			{ "available", World::Enabled() && !broken }, { "active", running }, { "pendingFrame", pending },
			{ "failed", broken }, { "reason", s.reason }, { "mode", modes[static_cast<std::size_t>(s.limit.mode)] },
			{ "id", s.limit.id }, { "proof", s.proof }, { "frames", s.frames }, { "maxFrames", s.limit.frames },
			{ "scans", s.limit.scans }, { "next", s.seek }, { "draining", s.draining }, { "queryWait", s.waitForQuery },
			{ "depthDraws", t.depthDraws }, { "ordinary", t.ordinary }, { "pending", t.pending },
			{ "captured", t.captured }, { "opportunities", t.opportunities }, { "checks", t.checks },
			{ "guarded", t.guarded }, { "eligible", t.eligible }, { "proofMesh", t.proofMesh }, { "proofMiss", t.proofMiss },
			{ "uploaded", t.uploaded }, { "invoked", t.invoked }, { "restored", t.restored },
			{ "terminalSkipped", t.skipped },
			{ "outcomes", std::move(outcomes) }, { "unsupportedState", std::move(domain) },
			{ "authority", { { "phase", Query::PhaseName(q.phase) }, { "route", Query::RouteName(q.route) },
				{ "nativeIndexed", q.nativeIndexed }, { "hook", q.indexedAvailable }, { "activeQueries", q.activeQueries },
				{ "denials", std::move(denials) } } },
			{ "cameraProducer", UtilityFrame::Status() },
			{ "shader", { { "ready", vs.ready }, { "generation", vs.generation },
				{ "exact", vs.exactCreations }, { "other", vs.unknownCreations },
				{ "unavailable", vs.unavailableCreations }, { "stale", vs.staleCompletions } } },
			{ "oracle", { { "phase", Probe::Name(r.phase) }, { "reason", Probe::Name(r.reason) },
				{ "denial", Probe::Name(r.lastRejected) }, { "cursor", r.ticket.cursor },
				{ "submitted", t.submitted }, { "passed", t.passed }, { "failed", t.failed }, { "empty", t.empty },
				{ "indices", r.submittedIndices }, { "polls", r.nonblockingPolls },
				{ "native", r.pixels.nativeCovered }, { "candidate", r.pixels.candidateCovered },
				{ "coverageErrors", r.pixels.coverageMismatches }, { "depthErrors", r.pixels.depthMismatches },
				{ "stencilErrors", r.pixels.stencilMismatches }, { "stencilChanged", r.pixels.stencilChanged },
				{ "maxDelta", r.pixels.maxDepthDelta } } }
		};
	}
}
