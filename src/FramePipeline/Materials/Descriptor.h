#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace FramePipeline::Materials
{
	using Word = std::uint32_t;
	using Serial = std::uint64_t;
	inline constexpr std::size_t kMaterialSlots = 16;
	inline constexpr Word kMissing = ~Word{};

	// Full b1 addressing envelope for the current Lighting declarations.
	// A certified layout supplies component read masks and writes zero to unused lanes.
	struct alignas(16) Constants
	{
		std::array<Word, 12> vs{};
		std::array<Word, 72> ps{};
		friend bool operator==(const Constants&, const Constants&) = default;
	};
	static_assert(sizeof(Constants) == 336 && offsetof(Constants, ps) == 48 && std::is_trivially_copyable_v<Constants>);

	struct ViewIdentity
	{
		Serial object{}, revision{};
		friend bool operator==(const ViewIdentity&, const ViewIdentity&) = default;
	};

	// Address-free. Actual texture and sampler objects remain in their normal bindings.
	struct Descriptor
	{
		Serial device{}, bindingGeneration{}, shaderGeneration{}, vs{}, ps{}, layout{};
		Word technique{}, rawTechnique{};
		Word viewMask{}, samplerMask{};
		Word vertexConstants{};
		std::array<Word, 3> pixelConstants{};
		std::array<ViewIdentity, kMaterialSlots> views;
		std::array<Serial, kMaterialSlots> samplers{};
		Constants constants;

		[[nodiscard]] bool Valid() const noexcept
		{
			if (!device || !bindingGeneration || !shaderGeneration || !vs || !ps || !layout ||
			    ((viewMask | samplerMask) & ~0xffffu) || vertexConstants & ~0xfffu ||
			    pixelConstants.back() & ~0xffu ||
			    !(vertexConstants | pixelConstants[0] | pixelConstants[1] | pixelConstants[2]))
				return false;
			for (Word i = 0; i < kMaterialSlots; ++i) {
				const auto& view = views[i];
				if ((view.object == 0) != (view.revision == 0) ||
				    (!(viewMask & (1u << i)) && view.object) ||
				    (!(samplerMask & (1u << i)) && samplers[i]))
					return false;
			}
			for (Word i = 0; i < constants.vs.size(); ++i)
				if (!(vertexConstants & (1u << i)) && constants.vs[i])
					return false;
			for (Word i = 0; i < constants.ps.size(); ++i)
				if (!(pixelConstants[i / 32] & (1u << (i % 32))) && constants.ps[i])
					return false;
			return true;
		}

		friend bool operator==(const Descriptor&, const Descriptor&) = default;
	};

	struct Ref
	{
		Serial device{}, table{}, version{};
		Word index{ kMissing };
		[[nodiscard]] explicit operator bool() const noexcept { return device && table && version && index != kMissing; }
		friend bool operator==(const Ref&, const Ref&) = default;
	};
	static_assert(std::is_trivially_copyable_v<Descriptor> && std::is_trivially_copyable_v<Ref>);
}
