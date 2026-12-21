#include "WorldPack.h"

#include "Globals.h"
#include "Provider.h"
#include "State.h"
#include "Trial.h"
#include "Utils/VersionedRelocation.h"

#include <array>
#include <atomic>
#include <chrono>
#include <fstream>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string_view>
#include <thread>
#include <utility>

namespace WorldPack
{
	namespace
	{
		using namespace Detail;
		using Json = nlohmann::json;
		using Group = RE::BSGraphics::ConstantGroup;
		using VertexShader = RE::BSGraphics::VertexShader;
		using PackFn = std::uint64_t (*)(Group*, const RE::NiTransform*, std::uint32_t);
		using Counts = std::array<Site, calls.size()>;
		constexpr std::array modeNames{ "stock", "check", "fast" };
		constexpr std::size_t reserveBytes = calls.size() * 14;
		static_assert(sizeof(RE::NiTransform) == 52 && offsetof(Group, data) == 8);
		static_assert(offsetof(VertexShader, constantBuffers) + sizeof(Group) * 2 == 0x38 && offsetof(VertexShader, constantTable) == 0x50);

		// Hold each buffer only until the next Present. The driver cannot reuse
		// its address during a frame and no mapped pointer enters the cache.
		struct Capacity
		{
			winrt::com_ptr<ID3D11Buffer> buffer;
			std::uint32_t bytes{};
		};

		struct Local
		{
			Counts sites{};
			std::uint64_t id{};
			Mode mode{};
			std::array<Capacity, 8> entries{};
			std::size_t next{};
			std::uint64_t descriptions{};

			std::uint32_t Width(REX::W32::ID3D11Buffer* raw)
			{
				auto* buffer = REX::W32::AsReal(raw);
				for (const auto& entry : entries)
					if (entry.buffer.get() == buffer)
						return entry.bytes;
				auto& entry = entries[next++ % entries.size()];
				entry.buffer.copy_from(buffer);
				D3D11_BUFFER_DESC desc{};
				buffer->GetDesc(&desc);
				++descriptions;
				entry.bytes = (desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER) && desc.Usage == D3D11_USAGE_DYNAMIC &&
				                      (desc.CPUAccessFlags & D3D11_CPU_ACCESS_WRITE) ?
				                  desc.ByteWidth :
				                  0;
				return entry.bytes;
			}
		};

		struct Trial
		{
			std::uint64_t id{};
			Mode mode{};
			std::thread::id owner;
			std::uint64_t deadline{};
			std::uint32_t frames{};
			std::uint32_t maxFrames{};
			bool pending{};
			Counts sites{};
			std::uint64_t descriptions{};
			const char* reason{ "idle" };
		};

		// DevBench only sees copies made at frame boundaries. The hot path has
		// one presenting owner. Other threads always go straight to the engine.
		std::mutex worldPackLock;
		Trial trial;
		thread_local Local local;
		thread_local bool admitted{};
		std::atomic<bool> failed{};
		bool armed{};
		bool installed{};
		const char* installation = "markerMissing";
		PackFn original{};
		VertexShader* const* currentVS{};
		const float* origin{};
		const void* worldPackScratch{};
		std::array<std::uintptr_t, calls.size()> installedTargets{};
		std::array<std::uintptr_t, calls.size()> thunkTargets{};

		std::uint64_t Bytes(std::uintptr_t address, std::size_t length)
		{
			const auto* p = reinterpret_cast<const std::uint8_t*>(address);
			std::uint64_t hash = 14695981039346656037ull;
			for (std::size_t i = 0; i < length; ++i)
				hash = (hash ^ p[i]) * 1099511628211ull;
			return hash;
		}

		bool Intact(std::uintptr_t base, bool hooked)
		{
			const auto text = REL::Module::get().segment(REL::Segment::textx);
			const auto inside = [&](std::uintptr_t p, std::size_t n) {
				return p >= text.address() && n <= text.size() && p - text.address() <= text.size() - n;
			};
			if (!inside(base + 0x12F4430, 0xC2) || !inside(base + 0x12C3440, 0xDB) ||
				Bytes(base + 0x12F4430, 0xC2) != 0x9FCF02964C8E8165ull ||
				Bytes(base + 0x12C3440, 0xDB) != 0x54F487932E4AD85Cull)
				return false;
			for (std::size_t i = 0; i < calls.size(); ++i) {
				const auto call = base + calls[i];
				const auto expected = hooked ? installedTargets[i] : base + 0x12F4430;
				if (!expected || !inside(call, 5) || !Util::VersionedRelocation::IsCallTo(call, expected) ||
					(hooked && !IsThunk(reinterpret_cast<const void*>(expected), thunkTargets[i])))
					return false;
			}
			return true;
		}

		template <std::size_t Index>
		std::uint64_t Pack(Group* group, const RE::NiTransform* input, std::uint32_t selector)
		{
			if (!admitted || !OwnerCall(globals::d3d::context))
				return original(group, input, selector);

			auto& site = local.sites[Index];
			const auto* vs = *currentVS;
			const auto outcome = Evaluate<Index>(local.mode, site, globals::state->inWorld, group, vs, input, origin, worldPackScratch, selector,
				[vs](auto* buffer) {
					const auto capacity = local.Width(buffer);
					if (vs != *currentVS || !OwnerCall(globals::d3d::context))
						live.Reset();
					return capacity;
				},
				[&](void* destination) {
					Group mirror{ group->buffer, destination };
					return original(&mirror, input, selector);
				}, live);
			++site.counts[outcome];
			if (outcome == Applied)
				return 0;
			if (outcome == Mismatch) {
				failed.store(true);
				active.store(0);
			}
			return original(group, input, selector);
		}

		void Stop(const char* reason)
		{
			writingThread.store(0);
			active.store(0);
			trial.reason = reason;
		}

		bool CheckOwnership()
		{
			if (provider.Intact(globals::d3d::context) && Intact(REL::Module::get().base(), true))
				return true;
			failed.store(true);
			Stop("ownershipChanged");
			return false;
		}
	}

	std::size_t Reserve()
	{
#ifdef DEVBENCH_BRIDGE_ENABLED
		armed = REL::Module::get().version() == SKSE::RUNTIME_SSE_1_5_97 &&
		        bool(std::ifstream(R"(Data\SKSE\Plugins\CommunityShaders\WorldPack.enable)"));
		if (armed) {
			for (const auto* conflict : { "Transforms.enable", "InverseSkip.enable", "InverseSkip.observe", "InverseSkip.stock", "LightColorTrial.enable" }) {
				std::error_code ec;
				if (std::filesystem::exists(std::filesystem::path{ R"(Data\SKSE\Plugins\CommunityShaders)" } / conflict, ec) || ec) {
					armed = false;
					installation = "conflictingMarkers";
					break;
				}
			}
		}
		watch = armed;
#endif
		return armed ? reserveBytes : 0;
	}

	void Install()
	{
		std::scoped_lock lock(worldPackLock);
		if (!armed || installed)
			return;
		const auto base = REL::Module::get().base();
		if (REL::ID(100575).address() != base + 0x12F4430 || REL::ID(99814).address() != base + 0x12C3440 ||
			REL::ID(524859).address() != base + 0x30281F8 || REL::ID(524862).address() != base + 0x302820C ||
			REL::ID(524965).address() != base + 0x302AFD0 || !Intact(base, false)) {
			installation = "unexpectedCode";
			return;
		}
		auto& trampoline = SKSE::GetTrampoline();
		if (trampoline.free_size() < reserveBytes) {
			installation = "trampolineFull";
			return;
		}
		original = reinterpret_cast<PackFn>(base + 0x12F4430);
		currentVS = reinterpret_cast<VertexShader* const*>(base + 0x30281F8);
		origin = reinterpret_cast<const float*>(base + 0x302820C);
		worldPackScratch = reinterpret_cast<const void*>(base + 0x302AFD0);
		constexpr std::array<PackFn, calls.size()> thunks{ Pack<0>, Pack<1>, Pack<2>, Pack<3>, Pack<4> };
		for (std::size_t i = 0; i < calls.size(); ++i) {
			const auto address = base + calls[i];
			(void)trampoline.write_call<5>(address, thunks[i]);
			installedTargets[i] = Util::VersionedRelocation::GetCallTarget(address);
			thunkTargets[i] = reinterpret_cast<std::uintptr_t>(thunks[i]);
		}
		installed = true;
		installation = "installed";
		logger::info("[WorldPack] Lighting audit available, native path until a finite trial is requested");
	}

	void Frame(bool gameplay, bool healthy)
	{
		if (!admitted && !active.load(std::memory_order_relaxed))
			return;
		std::scoped_lock lock(worldPackLock);
		if (admitted) {
			admitted = false;
			mapReturn = 0;
			lease = {};
			live.Reset();
			const auto fp = _mm_getcsr();
			local.entries = {};
			_mm_setcsr(fp);
			local.next = 0;
			if (local.id == trial.id) {
				trial.pending = false;
				trial.sites = local.sites;
				trial.descriptions = local.descriptions;
				if (healthy && gameplay)
					++trial.frames;
			}
		}
		if (crossThread.load()) {
			failed.store(true);
			Stop("foreignContextThread");
			return;
		}
		if (failed.load()) {
			if (trial.reason == std::string_view("running"))
				Stop("mismatch");
			return;
		}
		if (!active.load())
			return;
		if (!healthy) {
			Stop("invalidPresent");
			return;
		}
		if (GetTickCount64() >= trial.deadline || !gameplay) {
			Stop(gameplay ? "deadline" : "menu");
			return;
		}
		if (trial.frames >= trial.maxFrames) {
			Stop("complete");
			return;
		}
		const auto thread = std::this_thread::get_id();
		if (trial.owner != std::thread::id{} && trial.owner != thread) {
			failed.store(true);
			Stop("ownerChanged");
			return;
		}
		if (!CheckOwnership())
			return;
		trial.owner = thread;
		if (local.id != trial.id) {
			local.id = trial.id;
			local.mode = trial.mode;
			local.sites = {};
			local.descriptions = 0;
		}
		live.Reset();
		lease = { trial.id, trial.deadline };
		mapReturn = REL::Module::get().base() + 0x12F2C6B;
		trial.pending = true;
		admitted = true;
		writingThread.store(GetCurrentThreadId());
	}

	Json Control(const Json& args)
	{
		if (!args.is_object() || (args.contains("action") && !args.at("action").is_string()))
			return { { "error", "Expected a string action" } };
		const auto action = args.value("action", "status");
		Trial snapshot;
		std::uint64_t activeId;
		bool broken;
		bool ready;
		const char* state;
		{
			std::scoped_lock lock(worldPackLock);
			const auto now = GetTickCount64();
			if (active.load() && now >= trial.deadline)
				Stop("deadline");
			if (action == "start") {
				if (!installed || failed.load() || active.load() || trial.pending || !provider.accepted || !CheckOwnership())
					return { { "error", "Need an idle verified SE 1.5.97 WorldPack trial" }, { "installation", installation }, { "provider", provider.status } };
				if (args.contains("frames") && (!args.at("frames").is_number_integer() || args.at("frames") < 1 || args.at("frames") > 1800))
					return { { "error", "Expected 1..1800 frames" } };
				if (args.contains("mode") && args["mode"] != "stock" && args["mode"] != "check" && args["mode"] != "fast")
					return { { "error", "Expected stock, check or fast" } };
				const auto mode = args.value("mode", "stock");
				const auto id = trial.id + 1;
				trial = {};
				trial.id = id;
				trial.mode = mode == "fast" ? Mode::Fast : mode == "check" ? Mode::Check :
				                                                             Mode::Stock;
				trial.maxFrames = args.value("frames", 240u);
				trial.deadline = now + 90000;
				trial.reason = "running";
				active.store(id);
			} else if (action == "stop") {
				if (!args.contains("id") || !args.at("id").is_number_integer() || args.at("id") != trial.id)
					return { { "error", "Expected current trial id" } };
				if (active.load())
					Stop("stop");
			} else if (action != "status") {
				return { { "error", "Expected start, status or stop" } };
			}
			snapshot = trial;
			activeId = active.load();
			broken = failed.load();
			ready = installed && !broken && provider.accepted;
			state = installation;
		}
		Json sites = Json::array();
		for (std::size_t i = 0; i < calls.size(); ++i) {
			Json item{ { "rva", calls[i] }, { "selector", selectors[i] } };
			for (std::size_t j = 0; j < Count; ++j)
				item[labels[j]] = snapshot.sites[i].counts[j];
			sites.push_back(std::move(item));
		}
		return { { "available", ready }, { "installation", state }, { "failed", broken }, { "active", activeId != 0 },
			{ "id", snapshot.id }, { "mode", modeNames[static_cast<std::size_t>(snapshot.mode)] }, { "frames", snapshot.frames },
			{ "descriptions", snapshot.descriptions }, { "pendingFrame", snapshot.pending },
			{ "maxFrames", snapshot.maxFrames }, { "provider", provider.status },
			{ "reason", snapshot.reason }, { "sites", std::move(sites) } };
	}
}
