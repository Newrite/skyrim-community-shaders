#pragma once

#include <cstdint>

struct ID3D11DeviceContext;
struct ID3D11Resource;
struct ID3D11VertexShader;
struct ID3D11PixelShader;
struct ID3D11ShaderResourceView;
namespace RE { class BSShader; }

namespace FramePipeline::Lighting::MaterialProbe
{
	struct Status
	{
		const char* mode{};
		std::uint64_t writerMaps{}, paired{}, sampled{}, limited{}, stageMiss{}, windowMiss{}, writerMiss{}, immutablePair{};
		std::uint64_t copyIssued{}, captured{}, uploaded{}, repeat{}, denied{};
		std::uint64_t nativeMapAttempts{}, directPaired{}, linearPaired{}, exactCloseMiss{};
		std::uint64_t nativeStages{}, replacementVS{}, replacementPS{}, effectivePaired{};
	};

	struct UnmapReceipt
	{
		std::uint64_t serial{}, frame{};
		bool linear{};
	};

	class LinearMaterialUnmap
	{
	public:
		LinearMaterialUnmap(const void* caller, const void* stack,
			ID3D11DeviceContext*, ID3D11Resource*, unsigned subresource) noexcept;
		~LinearMaterialUnmap();
		LinearMaterialUnmap(const LinearMaterialUnmap&) = delete;
		LinearMaterialUnmap& operator=(const LinearMaterialUnmap&) = delete;
	};

	struct Draw
	{
		ID3D11VertexShader* vs{};
		ID3D11PixelShader* ps{};
		ID3D11ShaderResourceView* diffuse{};
		ID3D11ShaderResourceView* normal{};
		std::uint64_t vsId{}, psId{};
		std::uint32_t technique{}, rawTechnique{};
		const RE::BSShader* shader{};
	};

	[[nodiscard]] bool Requested() noexcept;
	[[nodiscard]] bool ObserveRequested() noexcept;
	[[nodiscard]] bool ObservingWriter() noexcept;
	[[nodiscard]] Status Read() noexcept;
	void BeginWorld(std::uint64_t frame, std::uint64_t scene, std::uint64_t device,
		ID3D11DeviceContext*, std::uintptr_t image) noexcept;
	void EndWorld() noexcept;
	void Reset() noexcept;
	void Observe(const Draw&) noexcept;

	// Shared hooks call only these narrow observer edges. No mapped bytes are read here.
	void Mapped(const void* returnPC, const void* returnSlot, ID3D11DeviceContext*, ID3D11Resource*,
		unsigned subresource, unsigned mapType, unsigned flags, const void* descriptor, const void* data) noexcept;
	[[nodiscard]] UnmapReceipt Unmapping(const void* returnPC, const void* returnSlot,
		ID3D11DeviceContext*, ID3D11Resource*, unsigned subresource) noexcept;
	void Unmapped(UnmapReceipt) noexcept;
}
