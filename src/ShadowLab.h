#pragma once

#include <array>
#include <cstdint>
#include <string_view>
#include <nlohmann/json_fwd.hpp>

struct ID3D11DeviceContext;
struct ID3D11Buffer;

namespace RE
{
	class NiAVObject;
}

namespace ShadowLab
{
	struct Caster
	{
		uint32_t ref{}, base{}, formType{};
		std::string_view model, leaf;
		const RE::NiAVObject* geometry{};  // borrowed only while observing the native draw
		// SetupGeometry's renderer-data buffers. The observer verifies actual IA.
		const void* vertexBuffer{};
		const void* indexBuffer{};
		bool alpha{}, skinned{};
		std::array<float, 13> world{};
		bool hasWorld{};
	};

	struct DrawInput
	{
		uint32_t kind{}, count{}, first{}, instances{ 1 }, shader{}, descriptor{};
		int32_t baseVertex{};
		const Caster* caster{};  // borrowed for the duration of ObserveDraw
	};

	using IndexedCall = void (*)(ID3D11DeviceContext*, uint32_t, uint32_t, int32_t);

	// Call only after the actual DrawSurvey hooks were installed for this context.
	void HooksInstalled(ID3D11DeviceContext* context, bool allKinds) noexcept;
	bool Busy() noexcept;
	nlohmann::json Control(const nlohmann::json& args);

	void BeginFrame(ID3D11DeviceContext* context);
	void EndFrame();
	bool Active() noexcept;
	bool Observing() noexcept;

	class Scope
	{
	public:
		Scope(uint32_t cascade, const void* descriptorTransform);
		~Scope();
		Scope(const Scope&) = delete;
		Scope& operator=(const Scope&) = delete;

	private:
		uint32_t previous{};
		uint32_t index{};
		const void* source{};
		std::array<float, 16> previousMatrix{};
		bool active{};
	};

	// When true, the supplied original indexed call has already drawn the approved
	// proxy. Pass nullptr for draws that must only be observed.
	bool ObserveDraw(ID3D11DeviceContext* context, const DrawInput& draw, IndexedCall indexed = nullptr);
}
