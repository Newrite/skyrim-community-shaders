#pragma once

#include <cstdint>

struct ID3D11DeviceContext;
struct ID3D11Resource;
struct ID3D11VertexShader;
struct ID3D11PixelShader;
struct ID3D11ShaderResourceView;

namespace FramePipeline::Lighting::MaterialProbe
{
	struct Status
	{
		const char* mode{};
		std::uint64_t writerMaps{}, paired{}, sampled{}, limited{}, stageMiss{}, windowMiss{}, writerMiss{}, immutablePair{};
		std::uint64_t copyIssued{}, captured{}, uploaded{}, repeat{}, denied{};
	};

	struct Draw
	{
		ID3D11VertexShader* vs{};
		ID3D11PixelShader* ps{};
		ID3D11ShaderResourceView* diffuse{};
		ID3D11ShaderResourceView* normal{};
		std::uint64_t vsId{}, psId{};
		std::uint32_t technique{}, rawTechnique{};
	};

	[[nodiscard]] bool Requested() noexcept;
	[[nodiscard]] Status Read() noexcept;
	void BeginWorld(std::uint64_t frame, std::uint64_t scene, std::uint64_t device,
		ID3D11DeviceContext*, std::uintptr_t image) noexcept;
	void EndWorld() noexcept;
	void Reset() noexcept;
	void Observe(const Draw&) noexcept;

	// Shared hooks call only these narrow observer edges. No mapped bytes are read here.
	void Mapped(const void* returnPC, ID3D11DeviceContext*, ID3D11Resource*, unsigned subresource,
		unsigned mapType, unsigned flags, const void* data) noexcept;
	void Unmapping(ID3D11DeviceContext*, ID3D11Resource*, unsigned subresource) noexcept;
}
