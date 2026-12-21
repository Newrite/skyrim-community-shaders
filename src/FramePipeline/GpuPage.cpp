#include "GpuPage.h"

#include "Shaders/Bytecode.h"
#include "Utils/D3D.h"

#include <filesystem>
#include <new>

namespace FramePipeline
{
	namespace
	{
		using Microsoft::WRL::ComPtr;

		template <class T, std::size_t N>
		Word Upload(ID3D11DeviceContext1* context, ID3D11Buffer* target, const std::array<T, N>& input, Word count) noexcept
		{
			const auto bytes = static_cast<Word>(count * sizeof(T));
			const D3D11_BOX range{ 0, 0, 0, bytes, 1, 1 };
			context->UpdateSubresource(target, 0, &range, input.data(), 0, 0);
			return bytes;
		}

		[[nodiscard]] bool GraphicsMatch(ID3D11DeviceContext1* context, const Transport::DepthBindings& bind) noexcept
		{
			ComPtr<ID3D11VertexShader> vs;
			ComPtr<ID3D11InputLayout> layout;
			ComPtr<ID3D11Buffer> indices;
			DXGI_FORMAT format{};
			UINT offset{};
			context->VSGetShader(vs.GetAddressOf(), nullptr, nullptr);
			context->IAGetInputLayout(layout.GetAddressOf());
			context->IAGetIndexBuffer(indices.GetAddressOf(), &format, &offset);
			if (layout || vs.Get() != bind.shader || indices.Get() != bind.indices ||
			    format != DXGI_FORMAT_R32_UINT || offset)
				return false;
			std::array<ID3D11ShaderResourceView*, 3> reads{};
			context->VSGetShaderResources(61, 3, reads.data());
			const bool matched = reads == bind.inputs;
			for (auto* object : reads)
				if (object)
					object->Release();
			return matched;
		}

		[[nodiscard]] bool ComputeMatch(ID3D11DeviceContext1* context, const Transport::ComputeBindings& bind,
			const Transport::ConstantWindow& frame) noexcept
		{
			ComPtr<ID3D11ComputeShader> cs;
			context->CSGetShader(cs.GetAddressOf(), nullptr, nullptr);
			std::array<ID3D11ShaderResourceView*, 4> inputs{};
			std::array<ID3D11Buffer*, 2> constants{};
			std::array<ID3D11UnorderedAccessView*, 2> writes{};
			ComPtr<ID3D11ShaderResourceView> high;
			ComPtr<ID3D11Buffer> camera;
			UINT first{}, count{};
			context->CSGetShaderResources(0, 4, inputs.data());
			context->CSGetShaderResources(63, 1, high.GetAddressOf());
			context->CSGetConstantBuffers(0, 2, constants.data());
			context->CSGetConstantBuffers1(12, 1, camera.GetAddressOf(), &first, &count);
			context->CSGetUnorderedAccessViews(0, 2, writes.data());
			const bool match = cs.Get() == bind.shader && inputs == bind.inputs && high.Get() == bind.highInput &&
			                   constants == bind.constants && writes == bind.outputs && camera.Get() == frame.buffer &&
			                   first == frame.first && count == frame.count;
			auto release = [](const auto& items) {
				for (auto* object : items)
					if (object)
						object->Release();
			};
			release(inputs);
			release(constants);
			release(writes);
			return match;
		}
	}

	bool Kernels::Initialize(ID3D11Device* device, bool depth)
	{
		if (!device || FAILED(device->CreateVertexShader(Shaders::TaggedDepth, sizeof(Shaders::TaggedDepth),
		                  nullptr, vertex.ReleaseAndGetAddressOf())))
			return false;
		Util::SetResourceName(vertex.Get(), "FramePipeline::TaggedDepth");
		const auto create = [&](auto& target, const auto& data, const char* name) {
			if (FAILED(device->CreateComputeShader(data, sizeof(data), nullptr, target.ReleaseAndGetAddressOf())))
				return false;
			Util::SetResourceName(target.Get(), "FramePipeline::%s", name);
			return true;
		};
		return create(select, Shaders::PageSelect, "PageSelect") && create(scatter, Shaders::Scatter, "Scatter") &&
		       create(scatter16, Shaders::Scatter16, "Scatter16") &&
		       (!depth || (create(base, Shaders::BuildBase, "BuildBase") && create(reduce, Shaders::Reduce, "Reduce") &&
		                     create(pair, Shaders::ReducePair, "ReducePair")));
	}

	bool GpuPage::Buffer::Create(ID3D11Device* device, Word count, Word stride, UINT flags, UINT misc, const char* name)
	{
		if (!count || !stride || count > kMissing / stride)
			return false;
		const bool structured = (misc & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) != 0;
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = count * stride;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = flags;
		desc.MiscFlags = misc;
		desc.StructureByteStride = structured ? stride : 0;
		if (FAILED(device->CreateBuffer(&desc, nullptr, data.GetAddressOf())))
			return false;
		Util::SetResourceName(data.Get(), "FramePipeline::%s", name);
		if (flags & D3D11_BIND_SHADER_RESOURCE) {
			D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
			srv.Format = DXGI_FORMAT_UNKNOWN;
			srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			srv.Buffer.NumElements = count;
			if (FAILED(device->CreateShaderResourceView(data.Get(), &srv, read.GetAddressOf())))
				return false;
			Util::SetResourceName(read.Get(), "FramePipeline::%s SRV", name);
		}
		if (flags & D3D11_BIND_UNORDERED_ACCESS) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
			uav.Format = structured ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32_TYPELESS;
			uav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			uav.Buffer.NumElements = structured ? count : desc.ByteWidth / 4;
			uav.Buffer.Flags = structured ? 0u : D3D11_BUFFER_UAV_FLAG_RAW;
			if (FAILED(device->CreateUnorderedAccessView(data.Get(), &uav, write.GetAddressOf())))
				return false;
			Util::SetResourceName(write.Get(), "FramePipeline::%s UAV", name);
		}
		return true;
	}

	bool GpuPage::Allocate(ID3D11Device* device)
	{
		constexpr UINT structured = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		constexpr UINT raw = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
		constexpr UINT indirect = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
		constexpr UINT srv = D3D11_BIND_SHADER_RESOURCE;
		constexpr UINT uav = D3D11_BIND_UNORDERED_ACCESS;
		constexpr UINT cb = D3D11_BIND_CONSTANT_BUFFER;
		return device && !controls.data &&
		       controls.Create(device, 1, sizeof(Parameters), cb, 0, "Page controls") &&
		       cull.Create(device, 1, sizeof(Visibility::Constants), cb, 0, "Visibility controls") &&
		       bounds.Create(device, kMaxInstances, sizeof(Residency::Bound), srv, structured, "Draw bounds") &&
		       ranges.Create(device, kMaxInstances, sizeof(Packet), srv, structured, "Packets") &&
		       worlds.Create(device, kMaxInstances, sizeof(World), srv, structured, "World matrices") &&
		       instances.Create(device, kMaxInstances, sizeof(InstanceRecord), srv, structured, "Instances") &&
		       chunks.Create(device, kMaxChunks, sizeof(IndexChunk), srv, structured, "Index chunks") &&
		       offsets.Create(device, kMaxInstances, 8, srv | uav, structured, "Scatter offsets") &&
		       arguments.Create(device, kMaxInstances * 2, ScenePlan::kArgumentBytes, uav, raw | indirect, "Indirect arguments") &&
		       compact.Create(device, kMaxIndices, sizeof(Word), uav | D3D11_BIND_INDEX_BUFFER, raw, "Compact indices");
	}

	bool GpuPage::AllocateHierarchy(ID3D11Device* device) noexcept
	{
		if (!device || !controls.data)
			return false;
		ComPtr<ID3D11Device> actual;
		controls.data->GetDevice(actual.GetAddressOf());
		if (actual.Get() != device)
			return false;
		if (rootUpload)
			return true;
		decltype(rootUpload) scratch(new (std::nothrow) std::array<Visibility::Hierarchy::PacketRoot, kMaxInstances>);
		Buffer next;
		if (!scratch || !next.Create(device, kMaxInstances, sizeof(Visibility::Hierarchy::PacketRoot),
			D3D11_BIND_SHADER_RESOURCE, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, "Visibility packet roots"))
			return false;
		packetRoots = std::move(next);
		rootUpload = std::move(scratch);
		return true;
	}
}

namespace FramePipeline
{
	CommandResult GpuPage::Prepare(const DrawScope& scope, const Kernels& programs,
		const Residency::Views& atlas, const ScenePlan& plan, const PageUpload& live,
		const VisibilityInput& visibility, Timeline::Ticket ticket, const Hoist::PageOption& hoist,
		const Visibility::Hierarchy::PageOption& hierarchy) noexcept
	{
		namespace Hierarchy = Visibility::Hierarchy;
		ready = {};
		clips.Invalidate();
		selected = {};
		selectedHierarchy = {};
		uploadedBytes = 0;
		const auto& size = plan.size;
		if (!live.available || !live.AvailableFor(plan) || !ticket || !controls.data || !atlas.indices || !atlas.positions ||
		    atlas.arena != plan.stamp.arena || !size.instances || size.instances > kMaxInstances ||
		    !size.packets || size.packets > size.instances || !size.chunks || size.chunks > kMaxChunks ||
		    !size.indices || size.indices > kMaxIndices || !scope.camera.buffer)
			return { CommandStatus::Unready };
		const bool rootsOnly = hierarchy.mode == Hierarchy::Mode::RootsOnly;
		const bool hierarchyRequested = hierarchy.mode != Hierarchy::Mode::Off;
		auto* hierarchyKernel = hierarchyRequested && hierarchy.programs ? hierarchy.programs->Selector(hierarchy.mode) : nullptr;
		if (hierarchyRequested && (!scope.verify || !hierarchyKernel))
			return { CommandStatus::Unready };
		if (hierarchyRequested && (!rootUpload || !packetRoots.data || !packetRoots.read))
			return { CommandStatus::Allocation };

		auto* c = scope.context;
		Transport::ImmediateDepth state;
		if (!scope.Current() || !state.Begin(c, scope.original.shader, &scope.original))
			return { CommandStatus::Scope };

		c->UpdateSubresource(controls.data.Get(), 0, nullptr, &size, 0, 0);
		uploadedBytes = sizeof(Parameters) + sizeof(Visibility::Constants);
		uploadedBytes += Upload(c, bounds.data.Get(), live.BoundsFor(plan), size.instances);
		uploadedBytes += Upload(c, ranges.data.Get(), plan.packets, size.packets);
		if (!rootsOnly) {
			uploadedBytes += Upload(c, worlds.data.Get(), live.WorldsFor(plan), size.instances);
			uploadedBytes += Upload(c, instances.data.Get(), plan.instances, size.instances);
			uploadedBytes += Upload(c, chunks.data.Get(), plan.chunks, size.chunks);
		}
		Hierarchy::Selection hierarchySelection;
		ID3D11ShaderResourceView* rootView{};
		if (hierarchyRequested) {
			hierarchySelection.occupancy = Hierarchy::BuildPacketRoots(plan, live, *rootUpload);
			if (hierarchySelection.occupancy.roots) {
				uploadedBytes += Upload(c, packetRoots.data.Get(), *rootUpload, size.packets);
				rootView = packetRoots.read.Get();
			}
			if (rootView || rootsOnly)
				hierarchySelection.mode = hierarchy.mode;
		}

		// Visibility uses only the proven t3 view. Evaluate the contract against the
		// actual binding before the first dispatch, including possible implicit unbinds.
		const Transport::ComputeBindings choose{
			hierarchySelection.mode == Hierarchy::Mode::Off ? programs.select.Get() : hierarchyKernel,
			{ bounds.read.Get(), ranges.read.Get(), rootView, visibility.view },
			rootsOnly ? nullptr : worlds.read.Get(), { controls.data.Get(), cull.data.Get() }, { offsets.write.Get(), arguments.write.Get() }
		};
		if (!state.Select(choose, scope.camera))
			return FinishDepth(state, scope, CommandStatus::Binding, scope.verify);
		ComPtr<ID3D11ShaderResourceView> actual;
		if (visibility.view)
			c->CSGetShaderResources(3, 1, actual.GetAddressOf());
		selected = Visibility::BuildDispatch(visibility.requested, visibility.draw, visibility.pyramid, actual.Get());
		if (actual.Get() != visibility.view || (scope.verify && !ComputeMatch(c, choose, scope.camera)))
			return FinishDepth(state, scope, CommandStatus::Binding, true);
		c->UpdateSubresource(cull.data.Get(), 0, nullptr, &selected.constants, 0, 0);
		if (!scope.Current())
			return FinishDepth(state, scope, CommandStatus::Authority, true);
		c->Dispatch(size.packets, 1, 1);

		if (!rootsOnly) {
			const Transport::ComputeBindings scatter{
				atlas.indexStorage == Residency::IndexStorage::Typed16 ? programs.scatter16.Get() : programs.scatter.Get(),
				{ chunks.read.Get(), atlas.indices, offsets.read.Get(), nullptr },
				worlds.read.Get(), choose.constants, { compact.write.Get(), nullptr }
			};
			if (!state.Scatter(scatter) || (scope.verify && !ComputeMatch(c, scatter, scope.camera)))
				return FinishDepth(state, scope, CommandStatus::Binding, true);
			if (!scope.Current())
				return FinishDepth(state, scope, CommandStatus::Authority, true);
			c->Dispatch(size.chunks, 1, 1);
		}

		auto result = FinishDepth(state, scope, CommandStatus::Dispatched, scope.verify);
		if (result.restoreFailed || result.restoredAfterFailure)
			return result;
		if (!scope.Current())
			return { CommandStatus::Authority };
		if (!hierarchyRequested && !visibility.requested && !visibility.view && hoist.Admits(ticket, size.instances) &&
			clips.EnsureCapacity(scope, kMaxInstances, ticket.slot)) {
			const auto prepared = clips.Prepare(scope, *hoist.programs, hoist.WithWorld(worlds.read.Get()));
			if (prepared.restoreFailed || prepared.restoredAfterFailure)
				return prepared;
			if (!scope.Current())
				return { CommandStatus::Authority };
			if (prepared.status == CommandStatus::Dispatched) {
				result.hoisted = result.hoistDispatch = true;
				uploadedBytes += 16;
			}
		}
		commandBytes = ScenePlan::kArgumentBytes * (size.instances + size.packets);
		ownerCount = size.instances;
		arena = atlas.arena;
		selectedHierarchy = hierarchySelection;
		ready = ticket;
		return result;
	}

	CommandResult GpuPage::Draw(const DrawScope& scope, const Kernels& programs,
		const Residency::Views& atlas, Timeline::Ticket ticket, Word offset, const Hoist::PageOption& hoist) noexcept
	{
		if (!ticket || ticket != ready || atlas.arena != arena || !atlas.positions ||
		    selectedHierarchy.mode == Visibility::Hierarchy::Mode::RootsOnly ||
		    offset >= commandBytes || offset % ScenePlan::kArgumentBytes)
			return { CommandStatus::Unready };
		Transport::ImmediateDepth state;
		if (!scope.Current())
			return { .status = CommandStatus::Scope, .preflightDenied = true };
		if (!state.BeginDrawOnly(scope.context, scope.original.shader, &scope.original))
			return { CommandStatus::Scope };

		Transport::DepthBindings bind{
			programs.vertex.Get(), { atlas.positions, instances.read.Get(), worlds.read.Get() }, compact.data.Get()
		};
		const bool hoisted = hoist.Admits(ticket, ownerCount) &&
			clips.BindForDraw(scope, *hoist.programs, hoist.WithWorld(worlds.read.Get()), Hoist::VertexLayout::Tagged, bind);
		if (!state.BindDraw(bind) || (scope.verify && !GraphicsMatch(scope.context, bind)))
			return FinishDepth(state, scope, CommandStatus::Binding, true);
		if (!scope.Current())
			return FinishDepth(state, scope, CommandStatus::Authority, true);

		scope.context->DrawIndexedInstancedIndirect(arguments.data.Get(), offset);
		// From this point the caller must never retry the original draw.
		auto result = FinishDepth(state, scope, CommandStatus::Issued, scope.verify, true);
		result.hoisted = hoisted;
		if (!result.restoreFailed && !scope.Current())
			result.status = CommandStatus::LostAfterIssue;
		return result;
	}

	bool GpuPool::Initialize(ID3D11Device* device, ID3D11DeviceContext1* context, bool depth)
	{
		if (!device || !context || owner || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE ||
		    device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0)
			return false;
		ComPtr<ID3D11Device> actual;
		context->GetDevice(actual.GetAddressOf());
		if (actual.Get() != device || !programs.Initialize(device, depth))
			return false;
		const D3D11_QUERY_DESC query{ D3D11_QUERY_EVENT, 0 };
		for (auto& event : events) {
			if (FAILED(device->CreateQuery(&query, event.ReleaseAndGetAddressOf())))
				return false;
			Util::SetResourceName(event.Get(), "FramePipeline::Retire");
		}
		device_ = device;
		context_ = context;
		owner = GetCurrentThreadId();
		std::error_code error;
		observeOverlap = std::filesystem::is_regular_file(
			"Data/SKSE/Plugins/CommunityShaders/FramePipelineUtilityOverlap.observe", error);
		return true;
	}

	bool GpuPool::Collect(Residency::Atlas& atlas, Timeline::Serial boundary) noexcept
	{
		if (!owner || GetCurrentThreadId() != owner || current)
			return false;
		if (observeOverlap && timeline.Healthy())
			overlap.Collect(boundary);
		const auto completed = timeline.Status().completed;
		if (!timeline.Collect([&](Timeline::Ticket ticket) noexcept {
			BOOL done = FALSE;
			const auto result = context_->GetData(events[ticket.slot].Get(), &done, sizeof(done),
				D3D11_ASYNC_GETDATA_DONOTFLUSH);
			const auto poll = result == S_FALSE || (result == S_OK && !done) ? Timeline::Poll::Pending :
			                  result == S_OK ? Timeline::Poll::Ready : Timeline::Poll::Error;
			if (observeOverlap)
				overlap.Observe(ticket, boundary, poll);
			return poll;
		}))
			return false;
		return completed == timeline.Status().completed || atlas.Reclaim(timeline.Status().completed);
	}

	Timeline::Ticket GpuPool::Begin() noexcept
	{
		if (!owner || GetCurrentThreadId() != owner || current)
			return {};
		current = timeline.Begin();
		return current;
	}

	bool GpuPool::Use(Timeline::Ticket ticket) noexcept
	{
		return owner && GetCurrentThreadId() == owner && current == ticket && timeline.Use(ticket);
	}

	GpuPage* GpuPool::Page(Timeline::Ticket ticket)
	{
		if (!Use(ticket))
			return nullptr;
		auto& page = pages[ticket.slot];
		if (!page) {
			auto candidate = std::make_unique<GpuPage>();
			if (!candidate->Allocate(device_.Get()))
				return nullptr;
			page = std::move(candidate);
		}
		return page.get();
	}

	bool GpuPool::Seal(Timeline::Ticket ticket, Timeline::Serial boundary) noexcept
	{
		if (!owner || GetCurrentThreadId() != owner || !ticket || current != ticket)
			return false;
		current = {};
		return timeline.Finish(ticket, [&](Timeline::Ticket issued) noexcept {
			context_->End(events[issued.slot].Get());
			const bool accepted = device_->GetDeviceRemovedReason() == S_OK;
			if (observeOverlap && accepted)
				overlap.Seal(issued, boundary);
			return accepted;
		});
	}
}
