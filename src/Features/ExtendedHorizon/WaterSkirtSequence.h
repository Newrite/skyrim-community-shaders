#pragma once

#include <cstdint>

namespace WaterSkirt
{
	// Applies to the synthetic Extended Horizon skirt only. A missing
	// permutation, an ordinary camera transition or an incomplete check
	// returns to observation. A submission error disables the whole path.
	enum class Step : uint8_t
	{
		Audit,
		Plain,
		Args,
		Single,
		Pair,
		Combined
	};

	struct Sample
	{
		bool error{}, observed{}, clean{};
		bool plain{}, args{}, single{}, paired{};
		bool skipped{}, unqualified{};
	};

	struct Sequence
	{
		Step step{};
		uint32_t cleanFrames{}, misses{}, cooldown{};
		bool disabled{};

		void Reset()
		{
			step = Step::Audit;
			cleanFrames = misses = cooldown = 0;
		}

		bool Ready()
		{
			if (disabled)
				return false;
			if (!cooldown)
				return true;
			--cooldown;
			return false;
		}

		void Transition(const Sample& s)
		{
			if (disabled)
				return;
			if (s.error) {
				disabled = true;
				return;
			}
			if (step == Step::Audit && s.clean) {
				if (++cleanFrames == 4)
					step = Step::Plain;
				return;
			}
			if (step == Step::Plain && s.plain) {
				step = Step::Args;
				return;
			}
			if (step == Step::Args && s.args) {
				step = Step::Single;
				return;
			}
			if (step == Step::Single && s.single) {
				step = Step::Pair;
				return;
			}
			if (step == Step::Pair && s.paired) {
				step = Step::Combined;
				return;
			}
			if (step == Step::Combined && !s.unqualified && (s.skipped || !s.observed)) {
				misses = 0;
				return;
			}

			// A gap can also mean an interior or the water leaving the view.
			// Recheck after a short delay, without submitting speculative work.
			cleanFrames = 0;
			step = Step::Audit;
			cooldown = s.observed ? (++misses >= 3 ? 120u : 8u) : 24u;
		}
	};
}
