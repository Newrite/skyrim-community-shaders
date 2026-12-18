#pragma once

#include <d3d11.h>
#include <wrl/client.h>

#include <cstdint>
#include <span>
#include <vector>

namespace LabCulling
{
	struct Bounds
	{
		float min[4], max[4];  // World-space xyz, fourth component ignored.
	};

	struct Group
	{
		Bounds bounds;
	};

	struct Instance
	{
		Bounds bounds;
		uint32_t group, draw, pad[2]{};
	};

	struct Draw
	{
		uint32_t indexCount, startIndex;
		int32_t baseVertex;
		uint32_t visibleBase, visibleCapacity;
	};

	struct Viewport
	{
		uint32_t x = 0, y = 0;                 // Integer origin of the cropped depth rectangle.
		float subpixelX = 0, subpixelY = 0;   // Fractional viewport origin within that rectangle.
		float width = 0, height = 0;           // Raster viewport dimensions before rounding.
		float minDepth = 0, maxDepth = 1;
	};

	struct Frame
	{
		float worldToClip[16];  // Row-major, row vectors, D3D clip volume.
		uint32_t width, height;   // Pixel dimensions of the viewport envelope.
		float minimumPixels;      // Cull when both dimensions fall below this. Zero disables.
		float depthBias;          // Positive separation required before rejecting.
		bool reverseZ;
		float worldOrigin[3]{};  // Subtracted before applying worldToClip.
		Viewport viewport{};     // Zero dimensions select the legacy full-texture viewport.
	};

	/// Validate a hardware viewport and derive its integer pixel envelope.
	bool SetViewport(Frame&, const D3D11_VIEWPORT&);

	/// Validate which end of the actual camera projection represents the near plane.
	bool SetDepthOrder(Frame&, std::span<const float, 16> projection, float nearPlane, float farPlane);

	struct DepthDiagnostics
	{
		const char* status = "not evaluated";
		uint32_t width = 0, height = 0, samples = 0, mip = 0;
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		HRESULT error = S_OK;
	};

	/// Conservative oracle that scans base-level pixels. Empty depth runs projection only.
	bool ReferenceVisible(const Bounds&, const Frame&, std::span<const float> depth = {});

	enum class Layout : uint32_t { Packets, Flat, Spatial };

	class Culling
	{
	public:
		/// Compile the five compute kernels from the supplied HLSL path.
		HRESULT Initialize(ID3D11Device*, const wchar_t* shaderPath, Layout layout = Layout::Packets,
			const wchar_t* spatialShaderPath = nullptr);
		uint32_t SpatialRoots() const { return layout_ == Layout::Spatial ? groupCount_ : 0; }
		uint32_t SpatialRecords() const { return spatialRecords_; }

		/// Replace the scene atomically. Group bounds must enclose their members.
		/// Draws reserve disjoint output ranges. Each slot must fit all of its instances.
		HRESULT Upload(std::span<const Group>, std::span<const Instance>, std::span<const Draw>);

		// Native early omission only. Disjoint ordered runs of leaves, with no
		// indirect arguments or index sources. A full Upload restores drawing.
		HRESULT UploadOcclusion(std::span<const Instance>, std::span<const uint32_t> members, const wchar_t* shader);
		ID3D11Buffer* HiddenCounts(uint64_t epoch, uint64_t pass) const noexcept
		{
			return epoch && pass && epoch == epoch_ && pass == pass_ && usedDepth_ ? hidden_.Get() : nullptr;
		}

		/// Dispatch on the render thread. Depth must be a complete, single-sample depth
		/// SRV from this exact frame and projection. Unbind writable depth and previous
		/// VisibleIndices() SRV bindings before calling. Null depth disables occlusion.
		/// Preserve the compute state that is used by this operation.
		HRESULT Execute(ID3D11DeviceContext*, const Frame&, ID3D11ShaderResourceView* trustedDepth = nullptr,
			uint64_t epoch = 0, uint64_t pass = 0);

		// The compact pass consumes exactly one indirect record per atlas member.
		// A new execute, failed dispatch or a new scene invalidates the old view.
		ID3D11ShaderResourceView* MemberVisibility(uint64_t epoch, uint64_t pass, size_t members) const noexcept
		{
			return epoch && pass && epoch == epoch_ && pass == pass_ && members == drawCount_ ? memberSRV_.Get() : nullptr;
		}

		/// Draw slot i uses indirect byte offset i * 20.
		ID3D11Buffer* IndirectArgs() const { return args_.Get(); }

		/// StructuredBuffer<uint>. Read visibleBase + SV_InstanceID in the vertex shader.
		ID3D11ShaderResourceView* VisibleIndices() const { return visibleSRV_.Get(); }

		bool UsedDepth() const { return usedDepth_; }
		const DepthDiagnostics& LastDepthDiagnostics() const { return depthDiagnostics_; }

	private:
		HRESULT ResizePyramid(uint32_t width, uint32_t height);

		Microsoft::WRL::ComPtr<ID3D11Device> device_;
		Microsoft::WRL::ComPtr<ID3D11ComputeShader> depthCopy_, reduce_, reset_, groups_, instances_;
		Microsoft::WRL::ComPtr<ID3D11Buffer> frameCB_, reduceCB_, args_;
		Microsoft::WRL::ComPtr<ID3D11ComputeShader> countHidden_;
		Microsoft::WRL::ComPtr<ID3D11Buffer> hidden_;
		Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> memberSRV_;
		uint64_t epoch_ = 0, pass_ = 0;
		Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> groupSRV_, instanceSRV_, drawsSRV_, groupResultSRV_, visibleSRV_, pyramidSRV_;
		Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> argsUAV_, groupsUAV_, visibleUAV_;
		std::vector<Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>> mipSRVs_;
		std::vector<Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView>> mipUAVs_;
		uint32_t groupCount_ = 0, instanceCount_ = 0, drawCount_ = 0;
		Layout layout_ = Layout::Packets;
		uint32_t spatialRecords_ = 0;
		bool usedDepth_ = false;
		DepthDiagnostics depthDiagnostics_;
		uint32_t pyramidWidth_ = 0, pyramidHeight_ = 0;
	};
}
