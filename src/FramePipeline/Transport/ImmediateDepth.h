#pragma once

#include <d3d11_1.h>
#include <wrl/client.h>

#include <array>

namespace FramePipeline::Transport
{
	struct ConstantWindow
	{
		ID3D11Buffer* buffer{};
		UINT first{};
		UINT count{ D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT };
	};

	struct ComputeBindings
	{
		ID3D11ComputeShader* shader{};
		std::array<ID3D11ShaderResourceView*, 4> inputs{};
		ID3D11ShaderResourceView* highInput{};
		std::array<ID3D11Buffer*, 2> constants{};
		std::array<ID3D11UnorderedAccessView*, 2> outputs{};
	};

	struct DepthBindings
	{
		ID3D11VertexShader* shader{};
		std::array<ID3D11ShaderResourceView*, 3> inputs{};
		ID3D11Buffer* indices{};
		DXGI_FORMAT indexFormat{ DXGI_FORMAT_R32_UINT };
		ID3D11InputLayout* instanceLayout{};
		ID3D11Buffer* instanceBuffer{};
		UINT instanceStride{};
		bool keepCurrentIndex{};
		const void* owner{};
	};

	struct GraphicsBaseline
	{
		ID3D11VertexShader* shader{};
		ID3D11InputLayout* layout{};
		ID3D11Buffer* indices{};
		DXGI_FORMAT format{ DXGI_FORMAT_R16_UINT };
		UINT offset{};
	};

	enum class State
	{
		Empty, Captured, CapturedDrawOnly, Selecting, Scattering, Drawing, Rejected, Restored, RestoreFailed
	};

	namespace detail
	{
		template <class T, std::size_t N>
		class References
		{
		public:
			References() = default;
			References(const References&) = delete;
			References& operator=(const References&) = delete;

			~References()
			{
				for (auto* object : slots)
					if (object)
						object->Release();
			}

			std::array<T*, N> slots{};
		};

		template <class Context>
		struct Snapshot
		{
			Microsoft::WRL::ComPtr<ID3D11VertexShader> vs;
			Microsoft::WRL::ComPtr<ID3D11ComputeShader> cs;
			Microsoft::WRL::ComPtr<ID3D11InputLayout> layout;
			Microsoft::WRL::ComPtr<ID3D11Buffer> indices;
			DXGI_FORMAT indexFormat{};
			UINT indexOffset{};
			References<ID3D11ShaderResourceView, 3> vsInputs;
			References<ID3D11ShaderResourceView, 4> csInputs;
			References<ID3D11ShaderResourceView, 1> highInput;
			References<ID3D11Buffer, 3> constants;
			References<ID3D11UnorderedAccessView, 2> outputs;
			std::array<UINT, 3> first{};
			std::array<UINT, 3> count{};

			bool CaptureGraphics(Context& context, const GraphicsBaseline* baseline = nullptr)
			{
				if (baseline) {
					if (!baseline->shader || !baseline->layout || !baseline->indices)
						return false;
					vs = baseline->shader;
					layout = baseline->layout;
					indices = baseline->indices;
					indexFormat = baseline->format;
					indexOffset = baseline->offset;
				} else {
					References<ID3D11ClassInstance, 1> linkage;
					UINT instances = 1;
					context.VSGetShader(vs.GetAddressOf(), linkage.slots.data(), &instances);
					if (instances || linkage.slots[0])
						return false;
					context.IAGetInputLayout(layout.GetAddressOf());
					context.IAGetIndexBuffer(indices.GetAddressOf(), &indexFormat, &indexOffset);
				}
				context.VSGetShaderResources(61, 3, vsInputs.slots.data());
				return true;
			}

			bool CaptureCompute(Context& context)
			{
				References<ID3D11ClassInstance, 1> linkage;
				UINT instances = 1;
				context.CSGetShader(cs.GetAddressOf(), linkage.slots.data(), &instances);
				if (instances || linkage.slots[0])
					return false;
				context.CSGetShaderResources(0, 4, csInputs.slots.data());
				context.CSGetShaderResources(63, 1, highInput.slots.data());
				context.CSGetConstantBuffers1(0, 2, constants.slots.data(), first.data(), count.data());
				context.CSGetConstantBuffers1(12, 1, constants.slots.data() + 2, first.data() + 2, count.data() + 2);
				context.CSGetUnorderedAccessViews(0, 2, outputs.slots.data());
				return true;
			}

			bool SameGraphics(const Snapshot& other) const
			{
				return vs.Get() == other.vs.Get() && layout.Get() == other.layout.Get() &&
				       indices.Get() == other.indices.Get() && indexFormat == other.indexFormat &&
				       indexOffset == other.indexOffset && vsInputs.slots == other.vsInputs.slots;
			}

			bool SameCompute(const Snapshot& other) const
			{
				if (cs.Get() != other.cs.Get() || csInputs.slots != other.csInputs.slots ||
					highInput.slots != other.highInput.slots || constants.slots != other.constants.slots ||
					outputs.slots != other.outputs.slots)
					return false;
				for (std::size_t i = 0; i < constants.slots.size(); ++i)
					if (constants.slots[i] && (first[i] != other.first[i] || count[i] != other.count[i]))
						return false;
				return true;
			}
		};

		template <class Context>
		class ImmediateDepthScope
		{
		public:
			ImmediateDepthScope() = default;
			ImmediateDepthScope(const ImmediateDepthScope&) = delete;
			ImmediateDepthScope& operator=(const ImmediateDepthScope&) = delete;

			// The caller holds the certified native DrawGuard for this entire scope,
			// including fallback and teardown, and has checked Utility depth eligibility.
			// Writable resources and all shader inputs are isolated from foreign bindings.
			// A baseline is optional and usable only from the same held lock, after
			// checking effective unlinked VS, IA layout, index format and index offset.
			[[nodiscard]] bool Begin(Context* context, ID3D11VertexShader* expectedVS, const GraphicsBaseline* baseline = nullptr)
			{
				return Capture(context, expectedVS, baseline, true);
			}

			// The separate preparation scope has already unbound its scratch UAVs.
			// The caller must attest the prepared data remains valid for this draw.
			[[nodiscard]] bool BeginDrawOnly(Context* context, ID3D11VertexShader* expectedVS, const GraphicsBaseline* baseline = nullptr)
			{
				return Capture(context, expectedVS, baseline, false);
			}

			[[nodiscard]] State Status() const noexcept { return state_; }
			[[nodiscard]] bool Uses(const Context* context) const noexcept { return context && context_ == context; }
			[[nodiscard]] bool DrawFor(const void* owner) const noexcept
			{
				return owner && state_ == State::Drawing && drawOwner_ == owner;
			}

			[[nodiscard]] bool MatchesCompute(const ComputeBindings& bind, ConstantWindow frame) const
			{
				if (state_ != State::Selecting && state_ != State::Scattering)
					return false;
				Snapshot<Context> observed;
				return observed.CaptureCompute(*context_) && observed.cs.Get() == bind.shader &&
				       observed.csInputs.slots == bind.inputs && observed.highInput.slots[0] == bind.highInput &&
				       observed.constants.slots[0] == bind.constants[0] && observed.constants.slots[1] == bind.constants[1] &&
				       observed.constants.slots[2] == frame.buffer && observed.first[2] == frame.first &&
				       observed.count[2] == frame.count && observed.outputs.slots == bind.outputs;
			}

			[[nodiscard]] bool MatchesDraw(const DepthBindings& bind) const
			{
				if (state_ != State::Drawing)
					return false;
				Snapshot<Context> observed;
				const auto index = bind.keepCurrentIndex ? saved_.indices.Get() : bind.indices;
				const auto format = bind.keepCurrentIndex ? saved_.indexFormat : bind.indexFormat;
				const auto offset = bind.keepCurrentIndex ? saved_.indexOffset : 0u;
				return observed.CaptureGraphics(*context_) && observed.vs.Get() == bind.shader &&
				       observed.layout.Get() == bind.instanceLayout && observed.indices.Get() == index &&
				       observed.indexFormat == format && observed.indexOffset == offset &&
				       observed.vsInputs.slots == bind.inputs &&
				       (!instanceChanged_ || MatchInstance(bind.instanceBuffer, bind.instanceStride, 0));
			}

			[[nodiscard]] bool Select(const ComputeBindings& selection, ConstantWindow frame)
			{
				if (state_ != State::Captured || !selection.shader || !frame.buffer ||
				    (!frame.count || frame.first % 16 || frame.count % 16 ||
				     frame.count > D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT))
					return false;
				context_->CSSetShader(selection.shader, nullptr, 0);
				context_->CSSetShaderResources(0, 4, selection.inputs.data());
				context_->CSSetShaderResources(63, 1, &selection.highInput);
				context_->CSSetConstantBuffers(0, 2, selection.constants.data());
				if (Whole(frame.first, frame.count))
					context_->CSSetConstantBuffers(12, 1, &frame.buffer);
				else
					context_->CSSetConstantBuffers1(12, 1, &frame.buffer, &frame.first, &frame.count);
				context_->CSSetUnorderedAccessViews(0, 2, selection.outputs.data(), keepCounts.data());
				selectConstants_ = selection.constants;
				selectHighInput_ = selection.highInput;
				computeChanged_ = true;
				state_ = State::Selecting;
				return true;
			}

			[[nodiscard]] bool Scatter(const ComputeBindings& scatter)
			{
				if (state_ != State::Selecting || !scatter.shader)
					return false;
				UnbindOutputs();
				context_->CSSetShader(scatter.shader, nullptr, 0);
				context_->CSSetShaderResources(0, 4, scatter.inputs.data());
				if (scatter.highInput != selectHighInput_)
					context_->CSSetShaderResources(63, 1, &scatter.highInput);
				if (scatter.constants != selectConstants_)
					context_->CSSetConstantBuffers(0, 2, scatter.constants.data());
				context_->CSSetUnorderedAccessViews(0, 2, scatter.outputs.data(), keepCounts.data());
				state_ = State::Scattering;
				return true;
			}

			[[nodiscard]] bool BindDraw(const DepthBindings& draw)
			{
				const bool instances = draw.instanceLayout && draw.instanceBuffer && draw.instanceStride;
				const bool partialInstance = !instances && (draw.instanceLayout || draw.instanceBuffer || draw.instanceStride);
				const bool validIndex = draw.keepCurrentIndex ?
					instances && !draw.indices :
					draw.indices && (draw.indexFormat == DXGI_FORMAT_R16_UINT || draw.indexFormat == DXGI_FORMAT_R32_UINT);
				if ((state_ != State::Scattering && state_ != State::CapturedDrawOnly) ||
				    !draw.shader || partialInstance || !validIndex)
					return false;
				if (instances)
					context_->IAGetVertexBuffers(1, 1, savedInstance_.GetAddressOf(), &savedInstanceStride_, &savedInstanceOffset_);
				if (computeChanged_)
					UnbindOutputs();
				context_->IASetInputLayout(draw.instanceLayout);
				if (!draw.keepCurrentIndex)
					context_->IASetIndexBuffer(draw.indices, draw.indexFormat, 0);
				if (instances) {
					const UINT offset = 0;
					context_->IASetVertexBuffers(1, 1, &draw.instanceBuffer, &draw.instanceStride, &offset);
				}
				context_->VSSetShader(draw.shader, nullptr, 0);
				context_->VSSetShaderResources(61, 3, draw.inputs.data());
				indexChanged_ = !draw.keepCurrentIndex;
				instanceChanged_ = instances;
				drawOwner_ = draw.owner;
				state_ = State::Drawing;
				return true;
			}

			[[nodiscard]] bool Restore(bool verify = false)
			{
				if (state_ == State::RestoreFailed)
					return false;
				const bool graphicsChanged = state_ == State::Drawing;
				const bool computeChanged = computeChanged_ && state_ != State::Restored;
				if (!graphicsChanged && !computeChanged) {
					if (state_ == State::Captured || state_ == State::CapturedDrawOnly)
						state_ = State::Restored;
					return true;
				}
				if (computeChanged && !graphicsChanged)
					UnbindOutputs();
				if (graphicsChanged) {
					if (indexChanged_)
						context_->IASetIndexBuffer(saved_.indices.Get(), saved_.indexFormat, saved_.indexOffset);
					if (instanceChanged_)
						context_->IASetVertexBuffers(1, 1, savedInstance_.GetAddressOf(), &savedInstanceStride_, &savedInstanceOffset_);
					context_->IASetInputLayout(saved_.layout.Get());
					context_->VSSetShaderResources(61, 3, saved_.vsInputs.slots.data());
					context_->VSSetShader(saved_.vs.Get(), nullptr, 0);
				}
				if (computeChanged) {
					context_->CSSetShaderResources(0, 4, saved_.csInputs.slots.data());
					context_->CSSetShaderResources(63, 1, saved_.highInput.slots.data());
					RestoreConstants(0, 0, 2);
					RestoreConstants(12, 2, 1);
					context_->CSSetUnorderedAccessViews(0, 2, saved_.outputs.slots.data(), keepCounts.data());
					context_->CSSetShader(saved_.cs.Get(), nullptr, 0);
				}

				if (verify) {
					Snapshot<Context> observed;
					if ((computeChanged && (!observed.CaptureCompute(*context_) || !saved_.SameCompute(observed))) ||
					    (graphicsChanged && (!observed.CaptureGraphics(*context_) || !saved_.SameGraphics(observed))) ||
					    (instanceChanged_ && !MatchInstance(savedInstance_.Get(), savedInstanceStride_, savedInstanceOffset_))) {
						failedFrom_ = state_;
						state_ = State::RestoreFailed;
						return false;
					}
				}
				state_ = State::Restored;
				return true;
			}

			// The caller still owns the certified restore endpoints. Retain the
			// first snapshot and verify one complete repair of its changed slots.
			[[nodiscard]] bool RetryRestore()
			{
				if (state_ != State::RestoreFailed || retried_)
					return false;
				retried_ = true;
				state_ = failedFrom_;
				return Restore(true);
			}

			~ImmediateDepthScope() { (void)Restore(); }

		private:
			bool MatchInstance(ID3D11Buffer* expected, UINT expectedStride, UINT expectedOffset) const
			{
				Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
				UINT stride{}, offset{};
				context_->IAGetVertexBuffers(1, 1, buffer.GetAddressOf(), &stride, &offset);
				return buffer.Get() == expected && (!buffer || (stride == expectedStride && offset == expectedOffset));
			}

			bool Capture(Context* context, ID3D11VertexShader* expectedVS, const GraphicsBaseline* baseline, bool compute)
			{
				if (state_ != State::Empty)
					return false;
				if (!context || !expectedVS || !saved_.CaptureGraphics(*context, baseline) ||
				    saved_.vs.Get() != expectedVS || (compute && !saved_.CaptureCompute(*context))) {
					state_ = State::Rejected;
					return false;
				}
				context_ = context;
				state_ = compute ? State::Captured : State::CapturedDrawOnly;
				return true;
			}

			static constexpr bool Whole(UINT first, UINT count) noexcept
			{
				return first == 0 && count == D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT;
			}

			void UnbindOutputs() const
			{
				constexpr ID3D11UnorderedAccessView* clear[2]{};
				context_->CSSetUnorderedAccessViews(0, 2, clear, keepCounts.data());
			}

			void RestoreConstants(UINT slot, UINT from, UINT length) const
			{
				const auto buffers = saved_.constants.slots.data() + from;
				std::array<UINT, 2> first{}, count{};
				bool sliced = false;
				for (UINT i = 0; i < length; ++i) {
					first[i] = buffers[i] ? saved_.first[from + i] : 0;
					count[i] = buffers[i] ? saved_.count[from + i] : D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT;
					sliced |= !Whole(first[i], count[i]);
				}
				if (sliced)
					context_->CSSetConstantBuffers1(slot, length, buffers, first.data(), count.data());
				else
					context_->CSSetConstantBuffers(slot, length, buffers);
			}

			static constexpr std::array<UINT, 2> keepCounts{ ~UINT{ 0 }, ~UINT{ 0 } };
			Context* context_{};
			Snapshot<Context> saved_;
			Microsoft::WRL::ComPtr<ID3D11Buffer> savedInstance_;
			std::array<ID3D11Buffer*, 2> selectConstants_{};
			ID3D11ShaderResourceView* selectHighInput_{};
			const void* drawOwner_{};
			UINT savedInstanceStride_{}, savedInstanceOffset_{};
			State state_{ State::Empty }, failedFrom_{ State::Empty };
			bool computeChanged_{}, indexChanged_{}, instanceChanged_{}, retried_{};
		};
	}

	using ImmediateDepth = detail::ImmediateDepthScope<ID3D11DeviceContext1>;
}
