#pragma once

#include "WaterPackets.h"

namespace RE
{
	class BSRenderPass;
}

namespace WaterNative
{
	inline thread_local uint32_t scopeDepth{};
	struct Scope
	{
		uint64_t serial;
		WaterPackets::Phase phase;
		const RE::BSRenderPass* pass;
		const RE::BSRenderPass* next;
		uint32_t technique;
		uint32_t flags;
		uint32_t nativeFrame;
	};

	struct Payload
	{
		WaterPackets::Tile tile{};
		std::array<std::byte, 96> vertexMaterial{};
		std::array<std::byte, 224> pixelMaterial{};
		uint32_t vertexBytes{}, pixelBytes{};
		ID3D11Buffer* materialVS{};
		ID3D11Buffer* materialPS{};
		std::array<float, 4> reflectionPlane{};
		std::array<float, 2> projectionData{};
		ID3D11Buffer* vsGeometry{};
		ID3D11Buffer* psGeometry{};
		uint64_t serial{};
	};

	struct Counters
	{
		uint64_t visits{};
		uint64_t underRoot{}, sharedBuffers{}, sharedMesh{};
		uint64_t shaderMismatch{}, lights{}, invalidProperty{}, alphaProperty{}, skin{}, wrongShape{}, wrongSize{};
		uint64_t vertexInvalid{}, pixelInvalid{}, wrongResource{}, wrongStorage{}, invalidOffset{};
		uint32_t exampleWidth{}, exampleFlags{};
		uint64_t eligible{};
		uint64_t wrongView{};
		uint64_t alpha{};
		uint64_t property{};
		uint64_t geometry{};
		uint64_t badUpload{};
		uint64_t vertexUploads{};
		uint64_t pixelUploads{};
		uint64_t completePayloads{};
		uint64_t incompleteScopes{};
	};

	// Apply and Observe both keep the engine's setup / restore and list walks.
	// Mode changes are requested by the integration at frame boundaries.
	void Configure(WaterPackets::Mode mode, bool specularOnly = false, bool gridAudit = false);
	const Counters& Stats();
	void ClearCounters();

	class NativePass
	{
	public:
		NativePass(RE::BSRenderPass*, uint32_t technique, bool alpha, uint32_t flags);
		~NativePass();
		NativePass(const NativePass&) = delete;
		NativePass& operator=(const NativePass&) = delete;
	private:
		bool opened_{};
	};

	// Called with the actual resource on the two native b2 Unmap edges, before
	// Unmap invalidates the game's mapped pointer. It never keeps that pointer.
	void CaptureGeometry(bool pixel, ID3D11Resource*);
	void CaptureMaterial(bool pixel, ID3D11Resource*);
	bool Compatible(const RE::BSRenderPass*, const RE::BSRenderPass*, uint32_t technique);

	// Synchronous D3D Draw hook. Return false for any partial or stale witness.
	// The integration checks the bound shaders, b2 resources and draw state in
	// the actual context before consuming the returned rows.
	const Scope* Current(Payload&);
	const Scope* Specular();
}
