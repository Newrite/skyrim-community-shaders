#include "UtilityFrame.h"
#include "FramePipeline/Pipeline.h"

#include "Globals.h"
#include "UtilityFrameSequence.h"
#include "UtilityCameraWriters.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string_view>

namespace UtilityFrame
{
	namespace
	{
		constexpr std::uintptr_t kProducer = 0xD6B210;
		constexpr std::uintptr_t kMapReturn = 0xD6B7EF;
		constexpr std::uintptr_t kUnmapReturn = 0xD6B8B2;
		constexpr std::uintptr_t kRendererContext = 0x3027EA0;
		constexpr std::uintptr_t kFrameBuffer = 0x3027E88;
		constexpr std::size_t kProducerBytes = 0x6B3;
		constexpr std::uintptr_t kProjectionFromReturnSlot = 0xC8;
		static_assert(offsetof(globals::FrameBuffer, CameraViewProj) == 128);
		static_assert(sizeof(globals::FrameBuffer) == 0x2D0);

		using Code = std::array<std::uint8_t, 24>;
		struct Entry
		{
			std::uintptr_t native{}, installed{}, forward{};
			Code before{}, after{}, saved{};
			std::uintptr_t terminal{};
			Code terminalBefore{};
		};

		std::uintptr_t image{};
		ID3D11DeviceContext* owner{};
		std::array<Entry, 2> methods;
		std::array<std::atomic_uint32_t, 2> routes{};
		bool attempted{};
		std::atomic_bool watching{};
		CameraWriters cameraWriters;
		std::atomic_uint64_t generation{};
		std::atomic<ID3D11Resource*> lastResource{};
		std::atomic<const char*> status{ "inactive" };

		struct Local
		{
			Sequence sequence;
			Words projection;
			ID3D11DeviceContext* context{};
			ID3D11Resource* resource{};
			const void* returnSlot{};
		};
		thread_local Local local;

		bool ProducerIntact() noexcept
		{
			const auto* bytes = reinterpret_cast<const std::uint8_t*>(image + kProducer);
			std::uint64_t value = 14695981039346656037ull;
			for (unsigned i = 0; i < kProducerBytes; ++i)
				value = (value ^ bytes[i]) * 1099511628211ull;
			return value == 0xD2557267BFF868E7ull;
		}

		std::uintptr_t Slot(ID3D11DeviceContext* context, unsigned index) noexcept
		{
			return (*reinterpret_cast<const std::uintptr_t* const*>(context))[14 + index];
		}

		bool SystemEntry(std::uintptr_t entry, Code& out) noexcept
		{
			try {
				const auto module = GetModuleHandleW(L"d3d11.dll");
				wchar_t path[MAX_PATH]{}, directory[MAX_PATH]{};
				const auto length = module ? GetModuleFileNameW(module, path, MAX_PATH) : 0;
				const auto systemLength = GetSystemDirectoryW(directory, MAX_PATH);
				if (!length || length >= MAX_PATH || !systemLength || systemLength >= MAX_PATH)
					return false;
				const auto expected = std::filesystem::path{ directory } / L"d3d11.dll";
				if (CompareStringOrdinal(expected.c_str(), -1, path, -1, TRUE) != CSTR_EQUAL)
					return false;
				const auto start = reinterpret_cast<std::uintptr_t>(module);
				const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(start);
				const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(start + dos->e_lfanew);
				if (entry < start || entry - start >= nt->OptionalHeader.SizeOfImage)
					return false;
				const auto delta = entry - start;
				auto section = IMAGE_FIRST_SECTION(nt);
				for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section) {
					if (!(section->Characteristics & IMAGE_SCN_MEM_EXECUTE) || delta < section->VirtualAddress)
						continue;
					const auto offset = delta - section->VirtualAddress;
					if (offset + out.size() > section->SizeOfRawData || offset + out.size() > section->Misc.VirtualSize)
						continue;
					std::ifstream file(std::filesystem::path{ path }, std::ios::binary);
					file.seekg(static_cast<std::streamoff>(section->PointerToRawData + offset));
					return file.read(reinterpret_cast<char*>(out.data()), out.size()) &&
					       std::memcmp(reinterpret_cast<const void*>(entry), out.data(), out.size()) == 0;
				}
			} catch (...) {
				return false;
			}
			return false;
		}

		bool ReadCode(std::uintptr_t address, Code& out, bool* isPrivate = nullptr) noexcept
		{
			MEMORY_BASIC_INFORMATION info{};
			const auto* code = reinterpret_cast<const void*>(address);
			if (!code || !VirtualQuery(code, &info, sizeof(info)) || info.State != MEM_COMMIT ||
			    (info.Protect & PAGE_GUARD))
				return false;
			const auto protection = info.Protect & 0xFF;
			const auto offset = address - reinterpret_cast<std::uintptr_t>(info.BaseAddress);
			if ((protection != PAGE_EXECUTE_READ && protection != PAGE_EXECUTE_READWRITE &&
			     protection != PAGE_EXECUTE_WRITECOPY) ||
			    offset > info.RegionSize || out.size() > info.RegionSize - offset)
				return false;
			std::memcpy(out.data(), code, out.size());
			if (isPrivate)
				*isPrivate = info.Type == MEM_PRIVATE;
			return true;
		}

		std::uintptr_t RelativeTarget(std::uintptr_t address, const Code& code) noexcept
		{
			if (code[0] == 0xEB)
				return static_cast<std::uintptr_t>(static_cast<std::intptr_t>(address) + 2 + static_cast<std::int8_t>(code[1]));
			if (code[0] != 0xE9)
				return 0;
			std::int32_t displacement{};
			std::memcpy(&displacement, code.data() + 1, sizeof(displacement));
			return static_cast<std::uintptr_t>(static_cast<std::intptr_t>(address) + 5 + displacement);
		}

		void DiagnoseBefore(unsigned slot, Entry& entry, bool diskRoot) noexcept
		{
			std::uint32_t flags = SeenBefore;
			Code code{};
			if (!diskRoot) {
				if (ReadCode(entry.native, code) && RelativeTarget(entry.native, code))
					flags |= RelativeRoot;
				routes[slot].store(flags, std::memory_order_release);
				return;
			}

			flags |= DiskRoot;
			code = entry.before;
			auto address = entry.native;
			for (unsigned depth = 0; depth < 4; ++depth) {
				const auto next = RelativeTarget(address, code);
				if (!next) {
					if (code[0] != 0xFF || code[1] != 0x25) {
						entry.terminal = address;
						entry.terminalBefore = code;
						flags |= DiskTerminal;
					}
					break;
				}
				flags |= RelativeRoot;
				if (!SystemEntry(next, code))
					break;
				address = next;
			}
			routes[slot].store(flags, std::memory_order_release);
		}

		void DiagnoseAfter(unsigned slot, const Entry& entry, std::uintptr_t installed,
			std::uintptr_t forward, std::uintptr_t hook) noexcept
		{
			auto flags = routes[slot].load(std::memory_order_relaxed) | SeenAfter;
			if (installed == entry.native)
				flags |= SameSlot;
			if (installed == hook)
				flags |= VtableHook;
			Code code{};
			if (ReadCode(entry.native, code) && code != entry.before)
				flags |= RootChanged;
			if (ReadCode(entry.terminal, code)) {
				if (code != entry.terminalBefore)
					flags |= TerminalChanged;
				if (RelativeTarget(entry.terminal, code))
					flags |= TerminalRelative;
			}
			bool isPrivate{};
			if (forward && forward != entry.native) {
				flags |= DistinctForward;
				if (ReadCode(forward, code, &isPrivate) && isPrivate)
					flags |= PrivateForward;
			}
			routes[slot].store(flags, std::memory_order_release);
		}

		const char* CameraStopName() noexcept
		{
			switch (cameraWriters.Reason()) {
			case CameraWriteStop::ExternalWrite: return "cameraExternalWrite";
			case CameraWriteStop::NewIdentity: return "cameraIdentityAfterSeal";
			case CameraWriteStop::Capacity: return "cameraIdentityCapacity";
			default: return nullptr;
			}
		}

		void Disable(const char* reason) noexcept
		{
			if (watching.exchange(false, std::memory_order_acq_rel))
				generation.fetch_add(1, std::memory_order_acq_rel);
			status.store(reason, std::memory_order_release);
		}

		bool ProviderIntact() noexcept
		{
			if (!watching.load(std::memory_order_acquire))
				return false;
			if (globals::d3d::context != owner ||
				*reinterpret_cast<ID3D11DeviceContext* const*>(image + kRendererContext) != owner) {
				Disable("contextChanged");
				return false;
			}
			for (unsigned i = 0; i < methods.size(); ++i) {
				const auto& entry = methods[i];
				if (Slot(owner, i) != entry.installed ||
					std::memcmp(reinterpret_cast<const void*>(entry.native), entry.after.data(), entry.after.size()) ||
					std::memcmp(reinterpret_cast<const void*>(entry.forward), entry.saved.data(), entry.saved.size())) {
					Disable("providerChanged");
					return false;
				}
			}
			return true;
		}

		ID3D11Resource* CurrentResource() noexcept
		{
			return *globals::game::perFrame.get();
		}

		bool Notice(ID3D11DeviceContext* context, ID3D11Resource* resource) noexcept
		{
			return watching.load(std::memory_order_acquire) && resource &&
			       (resource == CurrentResource() || resource == lastResource.load(std::memory_order_acquire) ||
			        (context == owner && local.sequence.InFlight()));
		}

		bool MatchingCall(ID3D11DeviceContext* context, ID3D11Resource* resource, unsigned subresource) noexcept
		{
			return context == owner && !subresource && resource == CurrentResource() && ProviderIntact();
		}
	}

	void BeforeInstall(ID3D11DeviceContext* context) noexcept
	{
		if (attempted) {
			Disable("contextReinit");
			return;
		}
		attempted = true;
		if (REL::Module::get().version() != SKSE::RUNTIME_SSE_1_5_97)
			return;
		try {
			if (!FramePipeline::Requested() && !std::ifstream(R"(Data\SKSE\Plugins\CommunityShaders\UtilityWorldCapture.enable)"))
				return;
		} catch (...) {
			return;
		}
		image = REL::Module::get().base();
		if (globals::game::perFrame.get() != reinterpret_cast<ID3D11Buffer**>(image + kFrameBuffer) || !ProducerIntact()) {
			Disable("nativeProducer");
			return;
		}
		if (!context || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE ||
			context != globals::d3d::context || context != *reinterpret_cast<ID3D11DeviceContext* const*>(image + kRendererContext)) {
			Disable("immediateContext");
			return;
		}
		const char* firstFailure{};
		for (unsigned i = 0; i < methods.size(); ++i) {
			auto& entry = methods[i];
			entry.native = Slot(context, i);
			const bool native = SystemEntry(entry.native, entry.before);
			DiagnoseBefore(i, entry, native);
			if (!native && !firstFailure)
				firstFailure = i ? "foreignUnmap" : "foreignMap";
		}
		if (firstFailure) {
			Disable(firstFailure);
			return;
		}
		owner = context;
		status.store("providerPending", std::memory_order_release);
	}

	void AfterInstall(std::uintptr_t mapForward, std::uintptr_t unmapForward,
		std::uintptr_t mapHook, std::uintptr_t unmapHook) noexcept
	{
		if (!owner || std::string_view{ Status() } != "providerPending")
			return;
		const std::array forwards{ mapForward, unmapForward };
		const std::array hooks{ mapHook, unmapHook };
		for (unsigned i = 0; i < methods.size(); ++i)
			DiagnoseAfter(i, methods[i], Slot(owner, i), forwards[i], hooks[i]);
		for (unsigned i = 0; i < methods.size(); ++i) {
			auto& entry = methods[i];
			entry.installed = Slot(owner, i);
			entry.forward = forwards[i];
			std::memcpy(entry.after.data(), reinterpret_cast<const void*>(entry.native), entry.after.size());
			const bool detoured = entry.installed == entry.native && entry.forward && entry.forward != entry.native &&
			                      entry.after[0] == 0xE9 && entry.before != entry.after;
			const bool replaced = entry.installed == hooks[i] && entry.forward == entry.native && entry.before == entry.after;
			if (!detoured && !replaced) {
				Disable(i ? "unmapChain" : "mapChain");
				return;
			}
			std::memcpy(entry.saved.data(), reinterpret_cast<const void*>(entry.forward), entry.saved.size());
		}
		watching.store(true, std::memory_order_release);
		status.store("waitingForProducer", std::memory_order_release);
	}

	std::uint64_t BeforeMap(const void* returnPC, const void* returnSlot, ID3D11DeviceContext* context,
		ID3D11Resource* resource, unsigned subresource, unsigned type, unsigned flags) noexcept
	{
		if (!Notice(context, resource))
			return 0;
		const auto change = generation.fetch_add(1, std::memory_order_acq_rel) + 1;
		const bool eligible = returnSlot && reinterpret_cast<std::uintptr_t>(returnPC) == image + kMapReturn &&
		                      type == D3D11_MAP_WRITE_DISCARD && !flags && MatchingCall(context, resource, subresource) &&
		                      !local.sequence.InFlight();
		if (eligible) {
			if (!ProducerIntact()) {
				Disable("producerChanged");
				local.sequence.Reset();
				return 0;
			}
			if (!cameraWriters.Admit(resource)) {
				if (const auto* reason = CameraStopName())
					Disable(reason);
				else
					status.store("cameraWriterDrain", std::memory_order_release);
				local.sequence.Reset();
				return 0;
			}
			const auto stackSource = reinterpret_cast<std::uintptr_t>(returnSlot) + kProjectionFromReturnSlot;
			std::memcpy(local.projection.data(), reinterpret_cast<const void*>(stackSource), sizeof(local.projection));
			lastResource.store(resource, std::memory_order_release);
			local.context = context;
			local.resource = resource;
			local.returnSlot = returnSlot;
		}
		return local.sequence.BeginMap(change, eligible, eligible && Finite(local.projection));
	}

	void AfterMap(std::uint64_t ticket, ID3D11DeviceContext* context, ID3D11Resource* resource, bool mapped) noexcept
	{
		if (ticket)
			local.sequence.FinishMap(ticket, Epoch(), mapped && MatchingCall(context, resource, 0));
	}

	std::uint64_t BeforeUnmap(const void* returnPC, const void* returnSlot, ID3D11DeviceContext* context,
		ID3D11Resource* resource, unsigned subresource) noexcept
	{
		if (!Notice(context, resource))
			return 0;
		const auto before = generation.fetch_add(1, std::memory_order_acq_rel);
		const bool eligible = reinterpret_cast<std::uintptr_t>(returnPC) == image + kUnmapReturn &&
		                      returnSlot == local.returnSlot && context == local.context && resource == local.resource &&
		                      MatchingCall(context, resource, subresource);
		return local.sequence.BeginUnmap(before, before + 1, eligible);
	}

	void AfterUnmap(std::uint64_t ticket, ID3D11DeviceContext* context, ID3D11Resource* resource) noexcept
	{
		if (!ticket)
			return;
		const auto valid = MatchingCall(context, resource, 0);
		local.sequence.FinishUnmap(ticket, Epoch(), valid);
		if (local.sequence.phase == Sequence::Phase::Published && watching.load(std::memory_order_acquire))
			status.store(local.sequence.finite ? "observedFinite" : "observedNonfinite", std::memory_order_release);
	}

	bool BeginExternalWrite(ID3D11Resource* destination) noexcept
	{
		const auto receipt = cameraWriters.BeginWrite(destination);
		if (const auto* reason = CameraStopName(); reason && watching.load(std::memory_order_acquire))
			Disable(reason);
		return receipt;
	}

	void EndExternalWrite() noexcept { cameraWriters.EndWrite(); }

	bool SealWriterIdentities() noexcept
	{
		return watching.load(std::memory_order_acquire) && cameraWriters.Seal();
	}

	bool Matches(ID3D11DeviceContext* context, ID3D11Buffer* buffer) noexcept
	{
		if (!context || !buffer || context != local.context || buffer != local.resource)
			return false;
		const auto epoch = Epoch();
		return local.sequence.Matches(epoch) && MatchingCall(context, buffer, 0) && Epoch() == epoch;
	}

	bool ReadProjection(ID3D11DeviceContext* context, ID3D11Buffer* frame, std::uint64_t epoch,
		Words& out) noexcept
	{
		if (!epoch || Epoch() != epoch || !Matches(context, frame))
			return false;
		out = local.projection;
		return Epoch() == epoch;
	}

	std::uint64_t Epoch() noexcept { return generation.load(std::memory_order_acquire); }
	bool Stable(ID3D11DeviceContext* context) noexcept { return context == owner && ProviderIntact(); }
	std::uint32_t RouteFlags(unsigned slotIndex) noexcept
	{
		return slotIndex < routes.size() ? routes[slotIndex].load(std::memory_order_acquire) : 0;
	}
	const char* Status() noexcept
	{
		if (const auto* reason = CameraStopName())
			return reason;
		return status.load(std::memory_order_acquire);
	}
}
