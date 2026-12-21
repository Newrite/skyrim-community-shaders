#pragma once

#include "ReceiverTrialData.h"

#include <nlohmann/json_fwd.hpp>

struct ID3D11DeviceContext;
struct ID3D11PixelShader;

namespace ReceiverTrial
{
	[[nodiscard]] std::size_t Reserve() noexcept;
	[[nodiscard]] bool CandidateRequested() noexcept;
	void Install();
	void MarkShader(ID3D11PixelShader* shader, std::uint32_t descriptor, std::span<const std::byte> bytes);
	void Present(ID3D11DeviceContext* context, bool gameplay, bool healthy);
	nlohmann::json Control(const nlohmann::json& args);

	inline thread_local bool inReceiver{};

	class DrawScope
	{
	public:
		DrawScope(ID3D11DeviceContext* ctx, unsigned indices, unsigned first, int base)
		{
			if (inReceiver)
				Begin(ctx, indices, first, base);
		}

		~DrawScope()
		{
			if (sample)
				Finish();
		}

		DrawScope(const DrawScope&) = delete;
		DrawScope& operator=(const DrawScope&) = delete;

	private:
		void Begin(ID3D11DeviceContext*, unsigned, unsigned, int);
		void Finish() noexcept;

		Sample* sample{};
		Clock::time_point start{};
		int slot = -1;
	};
}
