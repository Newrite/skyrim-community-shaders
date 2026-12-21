#include "PixelRuns.h"

#include "Features/DeveloperTools.h"
#include "Features/RenderDoc.h"
#include "Features/Upscaling.h"
#include "Globals.h"
#include "Policy.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string_view>

namespace PixelRuns
{
	namespace
	{
		using Json = nlohmann::json;
		using Clock = std::chrono::steady_clock;
		using View = ID3D11ShaderResourceView*;
		using Views = std::array<View, 16>;
		using Ids = std::array<std::uintptr_t, 16>;
		using Code = std::array<std::uint8_t, 24>;
		constexpr std::array modes{ "stock", "census", "check", "pilot", "measure" };
		constexpr std::uintptr_t site = 0xD70BEC;
		constexpr std::uintptr_t normalReturn = 0xD6C048;
		constexpr unsigned maxReads = 64;
		constexpr std::size_t reserve = 14;

		// Native PS mask load, skip, setter and loop. Only the first 20 bytes change.
		constexpr std::array<std::uint8_t, 73> expected{
			0x8B, 0x05, 0xC2, 0x72, 0x2B, 0x02, 0x85, 0xC0, 0x74, 0x3F,
			0x66, 0x66, 0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00,
			0x48, 0x8B, 0x0D, 0x99, 0x72, 0x2B, 0x02, 0x4D, 0x8D, 0x8E,
			0xF0, 0x7F, 0x02, 0x03, 0x0F, 0xBC, 0xD0, 0x41, 0xB8, 0x01,
			0x00, 0x00, 0x00, 0x0F, 0xB3, 0xD0, 0x89, 0x05, 0x94, 0x72,
			0x2B, 0x02, 0x4C, 0x8B, 0x11, 0x4D, 0x8D, 0x0C, 0xD1, 0x41,
			0xFF, 0x52, 0x40, 0x8B, 0x05, 0x83, 0x72, 0x2B, 0x02, 0x85,
			0xC0, 0x75, 0xCB
		};
		constexpr std::array<std::uint8_t, 5> originalCommit{ 0xE8, 0x68, 0x45, 0x00, 0x00 };
		auto patched = expected;
		std::array<std::uint8_t, reserve> stub{};
		std::uintptr_t jump{};
		std::uintptr_t base{};
		std::uint32_t* pendingBits{};
		ID3D11DeviceContext** engineContext{};
		View const* desired{};

		struct Counters
		{
			std::uint64_t graphics{}, ordinary{}, nonempty{}, unsupported{}, dirtySlots{}, runs{};
			std::uint64_t candidates{}, prefixSavings{}, applied{}, callsAvoided{}, explicitNulls{};
			std::uint64_t needsProof{}, blockedShape{}, overBudget{}, sampledShape{}, invalidOwner{}, nativeDifference{}, checks{};
			std::array<std::uint64_t, 17> widths{};
		};

		struct Session
		{
			std::uint64_t id{};
			Clock::time_point deadline{};
			Mode mode{};
			unsigned frames{}, maxFrames{};
			const char* reason{ "idle" };
			const char* provider{ "unchecked" };
			bool pending{};
			Counters stats{};
			std::array<Proof, 256> proof{};
			std::array<bool, 256> blocked{};
		};

		struct Identity
		{
			struct Hop
			{
				std::uintptr_t address{}, cell{}, target{};
				Code bytes{};
			};

			struct Stamp
			{
				std::array<Hop, 4> hops{};
				std::size_t count{};
			};

			ID3D11DeviceContext* context{};
			ID3D11Device* device{};
			std::uintptr_t setter{};
			Stamp setterProof{};
			std::uintptr_t getter{};
			Stamp getterProof{};
			bool good{};
		};

		struct Sample
		{
			Ids expected{};
			std::size_t index{};
			bool active{};
		};

		struct Local
		{
			std::uint64_t id{};
			Clock::time_point deadline{};
			Mode mode{};
			unsigned depth{}, reads{};
			bool ordinary{}, admitted{}, visiting{};
			std::array<std::uint8_t, 256> quota{};
			Counters stats{};
			Sample sample{};
			std::array<Proof, 256> proof{};
			std::array<bool, 256> blocked{};
			Identity owner{};
			const char* provider{ "unchecked" };
		};

		bool armed{};
		using Detail::installed;
		const char* installation = "disabled";
		std::mutex guard;
		Session trial;
		std::atomic_uint64_t live{};
		std::atomic_bool broken{};
		std::atomic<DWORD> armedThread{};
		std::atomic_bool strictThread{};
		DWORD presentOwner{};
		thread_local Local local;

		bool Matches(std::uintptr_t address, const auto& pattern) noexcept
		{
			return std::memcmp(reinterpret_cast<const void*>(address), pattern.data(), pattern.size()) == 0;
		}

		bool Intact() noexcept
		{
			return installed && jump && Matches(base + site, patched) && Matches(jump, stub) &&
			       Matches(base + normalReturn - originalCommit.size(), originalCommit);
		}

		std::uintptr_t Setter(ID3D11DeviceContext* context) noexcept
		{
			return (*reinterpret_cast<const std::uintptr_t* const*>(context))[8];
		}

		std::uintptr_t Getter(ID3D11DeviceContext* context) noexcept
		{
			return (*reinterpret_cast<const std::uintptr_t* const*>(context))[73];
		}

		bool ReadOnlyImage(std::uintptr_t address, std::size_t count, HMODULE module, bool execute) noexcept
		{
			MEMORY_BASIC_INFORMATION memory{};
			if (!VirtualQuery(reinterpret_cast<const void*>(address), &memory, sizeof(memory)) ||
				memory.State != MEM_COMMIT || memory.Type != MEM_IMAGE || memory.AllocationBase != module ||
				(memory.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
				return false;
			const auto offset = address - reinterpret_cast<std::uintptr_t>(memory.BaseAddress);
			const auto protection = memory.Protect & 0xFF;
			return offset <= memory.RegionSize && count <= memory.RegionSize - offset &&
				(protection == PAGE_EXECUTE_READ || (!execute && protection == PAGE_READONLY));
		}

		// Check the in-use setter's entry against the loaded system module and the
		// same module's on-disk executable section. A proxy or patched entry stays native.
		bool DirectEntry(std::uintptr_t address, Code& code) noexcept
		{
			try {
				const auto module = GetModuleHandleW(L"d3d11.dll");
				if (!module || !ReadOnlyImage(address, code.size(), module, true))
					return false;
				const auto start = reinterpret_cast<std::uintptr_t>(module);
				const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(start);
				const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(start + dos->e_lfanew);
				if (address < start || address - start >= nt->OptionalHeader.SizeOfImage)
					return false;
				const auto delta = address - start;
				auto section = IMAGE_FIRST_SECTION(nt);
				for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section) {
					if (!(section->Characteristics & IMAGE_SCN_MEM_EXECUTE) || delta < section->VirtualAddress)
						continue;
					const auto offset = delta - section->VirtualAddress;
					if (offset + code.size() > section->SizeOfRawData || offset + code.size() > section->Misc.VirtualSize)
						continue;
					wchar_t path[MAX_PATH]{};
					const auto len = GetModuleFileNameW(module, path, MAX_PATH);
					if (len == 0 || len >= MAX_PATH)
						return false;
					wchar_t system[MAX_PATH]{};
					const auto length = GetSystemDirectoryW(system, MAX_PATH);
					if (!length || length >= MAX_PATH)
						return false;
					const auto target = std::filesystem::path{ system } / L"d3d11.dll";
					if (CompareStringOrdinal(target.c_str(), -1, path, -1, TRUE) != CSTR_EQUAL)
						return false;
					std::ifstream file(std::filesystem::path{ path }, std::ios::binary);
					file.seekg(static_cast<std::streamoff>(section->PointerToRawData + offset));
					return file.read(reinterpret_cast<char*>(code.data()), code.size()) && Matches(address, code);
				}
			} catch (...) {
				return false;
			}
			return false;
		}

		bool CaptureChain(std::uintptr_t address, Identity::Stamp& proof) noexcept
		{
			const auto module = GetModuleHandleW(L"d3d11.dll");
			for (auto& hop : proof.hops) {
				if (!DirectEntry(address, hop.bytes))
					return false;
				hop.address = address;
				++proof.count;
				const auto& code = hop.bytes;
				if (code[0] == 0xE9) {
					std::int32_t relative{};
					std::memcpy(&relative, code.data() + 1, sizeof(relative));
					address += 5 + relative;
				} else if (code[0] == 0xEB) {
					address += 2 + static_cast<std::int8_t>(code[1]);
				} else if (code[0] == 0xFF && code[1] == 0x25) {
					std::int32_t relative{};
					std::memcpy(&relative, code.data() + 2, sizeof(relative));
					hop.cell = address + 6 + relative;
					if (!ReadOnlyImage(hop.cell, sizeof(hop.target), module, false))
						return false;
					std::memcpy(&hop.target, reinterpret_cast<const void*>(hop.cell), sizeof(hop.target));
					address = hop.target;
				} else if (code[0] == 0x48 && code[1] == 0xB8 && code[10] == 0xFF && code[11] == 0xE0) {
					std::memcpy(&address, code.data() + 2, sizeof(address));
				} else {
					return true;
				}
			}
			return false;
		}

		bool Stable(const Identity::Stamp& proof) noexcept
		{
			if (proof.count == 1)
				return Matches(proof.hops[0].address, proof.hops[0].bytes);
			for (std::size_t i = 0; i != proof.count; ++i) {
				const auto& hop = proof.hops[i];
				if (!Matches(hop.address, hop.bytes) ||
					(hop.cell && std::memcmp(reinterpret_cast<const void*>(hop.cell), &hop.target, sizeof(hop.target))))
					return false;
			}
			return proof.count != 0;
		}

		bool Current(const Identity& owner) noexcept
		{
			return owner.good && *engineContext == owner.context && owner.context == globals::d3d::context &&
			       owner.device == globals::d3d::device && Setter(owner.context) == owner.setter &&
			       Stable(owner.setterProof) && Getter(owner.context) == owner.getter && Stable(owner.getterProof);
		}

		const char* MutationBlock() noexcept
		{
			if (GetModuleHandleW(L"renderdoc.dll") ||
				(globals::features::developerTools.loaded && globals::features::renderDoc.enableRenderDocCapture))
				return "renderDoc";
			const auto& upscale = globals::features::upscaling;
			if (upscale.loaded && (upscale.IsBackendInitialized() || upscale.d3d12SwapChainActive ||
				upscale.settings.frameGenerationMode))
				return "frameTransport";
			return nullptr;
		}

		const char* ResolveOwner(Identity& owner) noexcept
		{
			auto* context = *engineContext;
			auto* device = globals::d3d::device;
			if (!context || !device || context != globals::d3d::context)
				return "engineContext";
			if (context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE || (device->GetCreationFlags() & D3D11_CREATE_DEVICE_DEBUG))
				return "debugOrDeferred";
			ID3D11DeviceContext* immediate = nullptr;
			device->GetImmediateContext(&immediate);
			const bool same = immediate == context;
			if (immediate)
				immediate->Release();
			if (!same)
				return "immediateAlias";
			owner = { context, device, Setter(context) };
			if (!CaptureChain(owner.setter, owner.setterProof))
				return "setterOwner";
			owner.getter = Getter(context);
			if (!CaptureChain(owner.getter, owner.getterProof))
				return "getterOwner";
			owner.good = true;
			return "direct";
		}

		void ReadBindings(ID3D11DeviceContext* context, Ids& identities) noexcept
		{
			Views slots{};
			context->PSGetShaderResources(0, static_cast<UINT>(slots.size()), slots.data());
			for (unsigned i = 0; i < slots.size(); ++i) {
				auto* view = slots[i];
				identities[i] = reinterpret_cast<std::uintptr_t>(view);
				if (view)
					view->Release();
			}
		}

		// In the original function the native loop begins at D70C00. Nonzero
		// masks reach this helper once. The existing loop handles the suffix.
		void __fastcall Process(std::uint32_t bits) noexcept
		{
			if (!local.admitted || local.depth != 1 || !local.ordinary || local.mode == Mode::Stock ||
			    live.load(std::memory_order_relaxed) != local.id || broken.load(std::memory_order_relaxed) ||
			    (local.mode != Mode::Measure && Clock::now() >= local.deadline))
				return;
			auto& stats = local.stats;
			++stats.nonempty;
			const auto run = Prefix(bits);
			if (!run.count) {
				++stats.unsupported;
				return;
			}
			++stats.widths[run.count];
			stats.dirtySlots += std::popcount(bits);
			stats.runs += RangeCount(bits);
			if (!run.Mergeable())
				return;
			++stats.candidates;
			stats.prefixSavings += run.count - 1;
			if (local.mode == Mode::Census)
				return;
			const auto index = run.Index();
			const auto& proof = local.proof[index];
			if (local.blocked[index]) {
				++stats.blockedShape;
				return;
			}
			if (!proof.Ready(local.mode)) {
				++stats.needsProof;
				return;
			}
			const bool validate = local.mode != Mode::Measure;
			// Give later ranges a chance even if the opening material changes
			// the same two texture slots thousands of times.
			if (validate && local.quota[index] >= Proof::threshold) {
				++stats.sampledShape;
				return;
			}
			if (validate && local.reads >= maxReads) {
				++stats.overBudget;
				return;
			}
			// A validation getter needs a pre-read ownership witness. Measure
			// has no getter and still checks the same owner before the setter.
			if (local.sample.active || local.visiting || (validate && (*pendingBits != bits || !Current(local.owner)))) {
				++stats.invalidOwner;
				broken.store(true);
				return;
			}
			if (validate) {
				// Retain no COM references. Capture the effective clean slots now,
				// after any output changes made earlier by this same commit.
				++local.reads;
				++local.quota[index];
				auto& sample = local.sample;
				sample.active = true;
				Ids before{};
				for (unsigned i = 0; i < sample.expected.size(); ++i)
					if (bits & (1u << i))
						sample.expected[i] = reinterpret_cast<std::uintptr_t>(desired[i]);
				ReadBindings(local.owner.context, before);
				for (unsigned i = 0; i < sample.expected.size(); ++i) {
					if ((bits & (1u << i)) == 0)
						sample.expected[i] = before[i];
					else if (sample.expected[i] != reinterpret_cast<std::uintptr_t>(desired[i]))
						broken.store(true);
				}
				sample.index = index;
			}
			if (*pendingBits != bits || !Current(local.owner)) {
				++stats.invalidOwner;
				broken.store(true);
			}
			if (live.load() != local.id || broken.load() || Clock::now() >= local.deadline) {
				local.sample.active = false;
				return;
			}
			if (local.mode == Mode::Check)
				return;
			for (unsigned i = run.first; i < run.first + run.count; ++i)
				stats.explicitNulls += desired[i] == nullptr;
			*pendingBits = bits & ~run.bits;
			local.visiting = true;
			local.owner.context->PSSetShaderResources(run.first, run.count, desired + run.first);
			local.visiting = false;
			++stats.applied;
			stats.callsAvoided += run.count - 1;
		}

		void Stop(const char* reason)
		{
			armedThread.store(0);
			strictThread.store(false, std::memory_order_relaxed);
			live.store(0);
			trial.reason = reason;
		}

		void Publish()
		{
			trial.provider = local.provider;
			trial.stats = local.stats;
			trial.proof = local.proof;
			trial.blocked = local.blocked;
		}
	}

	std::size_t Reserve()
	{
#ifdef DEVBENCH_BRIDGE_ENABLED
		armed = REL::Module::get().version() == SKSE::RUNTIME_SSE_1_5_97 &&
		        bool(std::ifstream(R"(Data\SKSE\Plugins\CommunityShaders\PixelRuns.enable)"));
#endif
		return armed ? reserve : 0;
	}

	void Install()
	{
		std::scoped_lock lock(guard);
		if (!armed || installed)
			return;
		installation = "unexpectedCode";
		base = REL::Module::get().base();
		if (REL::ID(75580).address() != base + 0xD705B0 || !Matches(base + site, expected) ||
		    !Matches(base + normalReturn - originalCommit.size(), originalCommit))
			return;
		auto& trampoline = SKSE::GetTrampoline();
		if (trampoline.free_size() < reserve) {
			installation = "trampolineFull";
			return;
		}
		pendingBits = reinterpret_cast<std::uint32_t*>(base + 0x3027EB4);
		engineContext = reinterpret_cast<ID3D11DeviceContext**>(base + 0x3027EA0);
		desired = reinterpret_cast<View const*>(base + 0x3027FF0);
		jump = reinterpret_cast<std::uintptr_t>(trampoline.allocate(reserve));
		const auto delta = static_cast<std::int64_t>(jump) - static_cast<std::int64_t>(base + site + 15);
		if (!jump || delta < INT32_MIN || delta > INT32_MAX) {
			installation = "trampolineRange";
			return;
		}
		const auto target = reinterpret_cast<std::uintptr_t>(&Process);
		stub[0] = 0xFF;
		stub[1] = 0x25;
		std::memcpy(stub.data() + 6, &target, sizeof(target));
		std::memcpy(reinterpret_cast<void*>(jump), stub.data(), stub.size());
		// mov ecx,[mask] / test ecx,ecx / jz next / call / jmp native mask reload
		const std::array<std::uint8_t, 20> replacement{
			0x8B, 0x0D, 0xC2, 0x72, 0x2B, 0x02, 0x85, 0xC9, 0x74, 0x3F,
			0xE8, 0, 0, 0, 0, 0xEB, 0x2E, 0x90, 0x90, 0x90
		};
		std::copy(replacement.begin(), replacement.end(), patched.begin());
		const auto displacement = static_cast<std::int32_t>(delta);
		std::memcpy(patched.data() + 11, &displacement, sizeof(displacement));
		if (!FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<const void*>(jump), stub.size()) ||
			!REL::safe_write(base + site, patched.data(), replacement.size(), expected.data(), replacement.size())) {
			installation = "patchRefused";
			return;
		}
		FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<const void*>(base + site), replacement.size());
		if (!Matches(base + site, patched) || !Matches(jump, stub) ||
			!Matches(base + normalReturn - originalCommit.size(), originalCommit)) {
			broken.store(true);
			installation = "verifyFailed";
			return;
		}
		installation = "installed";
		installed.store(true, std::memory_order_release);
		logger::info("PixelRuns available. Native PS bindings until a finite verified trial starts.");
	}

	bool Enter(bool compute, const void* returnPC) noexcept
	{
		if (!installed)
			return false;
		const auto tid = armedThread.load(std::memory_order_acquire);
		if (tid && tid != GetCurrentThreadId()) {
			if (strictThread.load(std::memory_order_relaxed))
				broken.store(true);
			return false;
		}
		if (!local.admitted)
			return false;
		if (local.depth) {
			++local.depth;
			if (local.sample.active || local.visiting)
				broken.store(true);
			return true;
		}
		// Metered stock and measure only count CPU opportunities here.
		// Process checks the deadline before any merged write. A timeout
		// invalidates the interval even on its last Present.
		if (local.mode != Mode::Stock && local.mode != Mode::Measure && Clock::now() >= local.deadline)
			return false;
		++local.depth;
		local.ordinary = !compute && reinterpret_cast<std::uintptr_t>(returnPC) == base + normalReturn;
		local.stats.graphics += !compute;
		local.stats.ordinary += local.ordinary;
		return true;
	}

	void Leave() noexcept
	{
		if (local.depth == 1 && local.sample.active) {
			auto& sample = local.sample;
			const auto index = sample.index;
			Ids actual{};
			if (Current(local.owner)) {
				ReadBindings(local.owner.context, actual);
				++local.stats.checks;
				if (broken.load() || *pendingBits != 0 || !Current(local.owner)) {
					broken.store(true);
				} else if (Same(actual.data(), sample.expected.data(), 16)) {
					local.proof[index].Accept(local.mode);
				} else if (local.mode == Mode::Check) {
					++local.stats.nativeDifference;
					local.blocked[index] = true;
				} else {
					broken.store(true);
				}
			} else {
				++local.stats.invalidOwner;
				broken.store(true);
			}
			sample.active = false;
		}
		--local.depth;
	}

	void Frame(bool gameplay, bool healthy)
	{
		if (!installed)
			return;
		std::scoped_lock lock(guard);
		const auto tid = GetCurrentThreadId();
		if (presentOwner && tid != presentOwner) {
			if (live.load() || trial.pending) {
				broken.store(true);
				Stop("ownerChanged");
			}
			return;
		}
		if (local.admitted) {
			local.admitted = false;
			trial.pending = false;
			Publish();
			// Publish a partial frame for diagnosis, but never count a stop
			// or a mid-frame timeout as a completed comparison interval.
			if (healthy && gameplay && live.load() == local.id && Clock::now() < trial.deadline)
				++trial.frames;
		}
		if (!healthy || !gameplay || (local.owner.good && !Current(local.owner))) {
			local = {};
			trial.proof = {};
			trial.blocked = {};
			if (live.load())
				Stop(!healthy ? "present" : !gameplay ? "menu" : "resourceChange");
			return;
		}
		if (broken.load()) {
			Stop("mismatchOrOwnerChange");
			return;
		}
		if (!live.load())
			return;
		if (Clock::now() >= trial.deadline) {
			Stop("deadline");
			return;
		}
		if (trial.frames >= trial.maxFrames) {
			Stop("complete");
			return;
		}
		if (!Intact() || local.depth) {
			broken.store(true);
			Stop("commitOwner");
			return;
		}
		const bool strict = RequiresDirectOwner(trial.mode);
		if (strict) {
			if (const auto* conflict = MutationBlock()) {
				trial.provider = conflict;
				local.owner = {};
				local.proof = {};
				local.blocked = {};
				trial.proof = {};
				trial.blocked = {};
				Stop("unverifiedProvider");
				return;
			}
		}
		presentOwner = tid;
		if (local.id != trial.id) {
			local.id = trial.id;
			local.deadline = trial.deadline;
			local.mode = trial.mode;
			local.stats = {};
			if (local.mode == Mode::Check) {
				local.proof = {};
				local.blocked = {};
			}
			if (!local.owner.good)
				local.provider = ResolveOwner(local.owner);
			Publish();
			if (!local.owner.good && strict) {
				Stop("unverifiedProvider");
				return;
			}
		}
		local.reads = 0;
		local.quota = {};
		local.admitted = true;
		trial.pending = true;
		strictThread.store(strict, std::memory_order_relaxed);
		armedThread.store(tid, std::memory_order_release);
	}

	Json Control(const Json& args)
	{
		if (!args.is_object() || (args.contains("action") && !args.at("action").is_string()))
			return { { "error", "Expected string action" } };
		const auto action = args.value("action", "status");
		Session s;
		bool active, ready, failed;
		const char* state;
		{
			std::scoped_lock lock(guard);
			const auto now = Clock::now();
			if (live.load() && now >= trial.deadline)
				Stop("deadline");
			if (action == "start") {
				if (!Intact() || trial.pending || live.load() || broken.load())
					return { { "error", "Need idle PixelRuns on verified SE code" }, { "installation", installation } };
				if (!args.contains("mode") || !args.at("mode").is_string())
					return { { "error", "Expected stock, census, check, pilot or measure" } };
				const auto mode = args.at("mode").get<std::string>();
				const auto it = std::find(modes.begin(), modes.end(), mode);
				if (it == modes.end())
					return { { "error", "Unknown mode" } };
				const auto selected = static_cast<Mode>(it - modes.begin());
				if (args.contains("frames") && (!args.at("frames").is_number_integer() || args.at("frames") < 1 || args.at("frames") > 1800))
					return { { "error", "Expected 1..1800 frames" } };
				if (selected == Mode::Pilot || selected == Mode::Measure) {
					bool any = false;
					for (std::size_t i = 0; i < trial.proof.size(); ++i)
						any |= !trial.blocked[i] && trial.proof[i].Ready(selected);
					if (!any)
						return { { "error", "No approved range. Complete check before pilot and pilot before measure." } };
				}
				trial.mode = selected;
				trial.reason = "running";
				trial.stats = {};
				trial.frames = 0;
				trial.maxFrames = args.value("frames", 240u);
				trial.deadline = now + std::chrono::seconds(90);
				live.store(++trial.id);
			} else if (action == "stop") {
				if (!args.contains("id") || !args.at("id").is_number_integer() || args.at("id") != trial.id)
					return { { "error", "Expected current trial id" } };
				if (live.load())
					Stop("stop");
			} else if (action != "status") {
				return { { "error", "Expected start, status or stop" } };
			}
			s = trial;
			active = live.load() != 0;
			failed = broken.load();
			ready = installed && !failed;
			state = installation;
		}
		const auto& t = s.stats;
		Json ranges = Json::array();
		for (std::size_t i = 0; i < s.proof.size(); ++i) {
			const auto& p = s.proof[i];
			if (p.native || p.merged || s.blocked[i])
				ranges.push_back({ { "slot", i / 16 }, { "count", i % 16 + 1 }, { "native", p.native },
					{ "merged", p.merged }, { "blocked", s.blocked[i] } });
		}
		return { { "available", ready }, { "installation", state }, { "provider", s.provider },
			{ "id", s.id }, { "active", active }, { "pendingFrame", s.pending }, { "failed", failed },
			{ "reason", s.reason }, { "mode", modes[static_cast<std::size_t>(s.mode)] },
			{ "frames", s.frames }, { "maxFrames", s.maxFrames }, { "graphics", t.graphics },
			{ "ordinary", t.ordinary }, { "nonempty", t.nonempty }, { "unsupported", t.unsupported },
			{ "dirtySlots", t.dirtySlots }, { "runs", t.runs }, { "widths", t.widths },
			{ "candidates", t.candidates }, { "prefixSavings", t.prefixSavings }, { "applied", t.applied },
			{ "callsAvoided", t.callsAvoided }, { "explicitNulls", t.explicitNulls }, { "needsProof", t.needsProof },
			{ "blockedShape", t.blockedShape }, { "overBudget", t.overBudget }, { "sampledShape", t.sampledShape }, { "invalidOwner", t.invalidOwner },
			{ "nativeDifference", t.nativeDifference }, { "checks", t.checks }, { "ranges", std::move(ranges) } };
	}
}
