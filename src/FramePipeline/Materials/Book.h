#pragma once

#include "Descriptor.h"

#include <algorithm>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

namespace FramePipeline::Materials
{
	struct Limits
	{
		Word capacity{ 1024 }, rowsPerFrame{ 256 }, spansPerFrame{ 32 };
		[[nodiscard]] bool Valid() const noexcept
		{
			return capacity && capacity <= 4096 && rowsPerFrame && rowsPerFrame <= capacity &&
			       spansPerFrame && spansPerFrame <= rowsPerFrame;
		}
	};

	struct Delta
	{
		Word first{}, count{};
		[[nodiscard]] explicit operator bool() const noexcept { return count != 0; }
	};

	/** @brief Owner-only table. Versions never authorize reuse of released GPU slots. */
	class Book
	{
	public:
		Book(Serial a_device, Serial a_table, Limits limits) :
			device(a_device), table(a_table), slots(limits.capacity), payloads(limits.capacity)
		{
			free.reserve(limits.capacity);
			lookup.reserve(limits.capacity);
			for (Word i = limits.capacity; i > 0; --i)
				free.push_back(i - 1);
		}

		Book(const Book&) = delete;
		Book& operator=(const Book&) = delete;

		[[nodiscard]] bool SerialAllowed(Serial serial) const noexcept
		{
			return serial > completed && serial >= lastRecorded;
		}

		[[nodiscard]] std::optional<Ref> Intern(const Descriptor& descriptor, Serial serial)
		{
			if (!SerialAllowed(serial) || descriptor.device != device || !descriptor.Valid())
				return std::nullopt;
			const auto hash = Hash(descriptor);
			const auto [first, end] = lookup.equal_range(hash);
			for (auto it = first; it != end; ++it) {
				auto& slot = slots[it->second];
				if (slot.descriptor == descriptor) {
					slot.lastUse = lastRecorded = serial;
					return Ref{ device, table, slot.version, it->second };
				}
			}
			if (!nextVersion || (free.empty() && !Evict()))
				return std::nullopt;
			const auto index = free.back();
			lookup.emplace(hash, index);
			free.pop_back();
			auto& slot = slots[index];
			slot.descriptor = descriptor;
			payloads[index] = descriptor.constants;
			slot.hash = hash;
			slot.lastUse = lastRecorded = serial;
			slot.version = nextVersion++;
			slot.active = true;
			slot.dirty = !slot.hasGpuBytes || slot.gpuBytes != descriptor.constants;
			return Ref{ device, table, slot.version, index };
		}

		[[nodiscard]] bool Validate(Ref ref) const noexcept
		{
			return ref && ref.device == device && ref.table == table && ref.index < slots.size() &&
			       slots[ref.index].active && slots[ref.index].version == ref.version;
		}

		[[nodiscard]] bool Matches(Ref ref, const Descriptor& descriptor) const noexcept
		{
			return Validate(ref) && slots[ref.index].descriptor == descriptor;
		}

		[[nodiscard]] bool Published(Ref ref) const noexcept
		{
			return Validate(ref) && !slots[ref.index].dirty;
		}

		[[nodiscard]] bool Touch(Ref ref, Serial serial) noexcept
		{
			if (!SerialAllowed(serial) || !Published(ref))
				return false;
			slots[ref.index].lastUse = lastRecorded = serial;
			return true;
		}

		void Invalidate(Ref ref) noexcept
		{
			if (Validate(ref))
				Retire(ref.index);
		}

		void InvalidateAll() noexcept
		{
			for (Word i = 0; i < slots.size(); ++i)
				if (slots[i].active)
					Retire(i);
		}

		[[nodiscard]] bool Reclaim(Serial serial) noexcept
		{
			if (!serial || serial < completed)
				return false;
			completed = serial;
			for (Word i = 0; i < slots.size(); ++i) {
				auto& slot = slots[i];
				if (slot.retired && slot.lastUse <= completed) {
					slot.retired = false;
					free.push_back(i);
				}
			}
			return true;
		}

		[[nodiscard]] Delta NextDirty(Word after, Word rowLimit) const noexcept
		{
			if (!rowLimit || after >= slots.size())
				return {};
			while (after < slots.size() && !Dirty(after))
				++after;
			Word count = 0;
			while (count < rowLimit && after + count < slots.size() && Dirty(after + count))
				++count;
			return { after, count };
		}

		[[nodiscard]] std::span<const Constants> Values(Delta delta, Serial serial) const noexcept
		{
			if (!SerialAllowed(serial) || !delta || delta.first >= slots.size() || delta.count > slots.size() - delta.first)
				return {};
			for (Word i = 0; i < delta.count; ++i)
				if (!Dirty(delta.first + i))
					return {};
			return std::span(payloads).subspan(delta.first, delta.count);
		}

		/// Call only after recording the corresponding UpdateSubresource on the same timeline.
		[[nodiscard]] bool Uploaded(Delta delta, Serial serial) noexcept
		{
			if (Values(delta, serial).empty())
				return false;
			for (Word i = delta.first; i < delta.first + delta.count; ++i) {
				auto& slot = slots[i];
				slot.gpuBytes = payloads[i];
				slot.hasGpuBytes = true;
				slot.dirty = false;
				slot.lastUse = serial;
			}
			lastRecorded = serial;
			return true;
		}

	private:
		struct Slot
		{
			Descriptor descriptor;
			Constants gpuBytes;
			Serial hash{}, version{}, lastUse{};
			bool active{}, dirty{}, retired{}, hasGpuBytes{};
		};

		static Serial Hash(const Descriptor& descriptor) noexcept
		{
			Serial hash = 0xcbf29ce484222325ull;
			const auto mix = [&hash](Serial bits) { hash = (hash ^ bits) * 0x100000001b3ull; };
			for (auto field : { descriptor.device, descriptor.bindingGeneration, descriptor.shaderGeneration,
			         descriptor.vs, descriptor.ps, descriptor.layout })
				mix(field);
			for (auto field : { descriptor.technique, descriptor.rawTechnique, descriptor.viewMask,
			         descriptor.samplerMask, descriptor.vertexConstants })
				mix(field);
			for (auto mask : descriptor.pixelConstants)
				mix(mask);
			for (auto view : descriptor.views) {
				mix(view.object);
				mix(view.revision);
			}
			for (auto sampler : descriptor.samplers)
				mix(sampler);
			for (auto bits : descriptor.constants.vs)
				mix(bits);
			for (auto bits : descriptor.constants.ps)
				mix(bits);
			return hash;
		}

		[[nodiscard]] bool Dirty(Word index) const noexcept
		{
			return slots[index].active && slots[index].dirty;
		}

		void Retire(Word index) noexcept
		{
			auto& slot = slots[index];
			const auto [first, end] = lookup.equal_range(slot.hash);
			for (auto it = first; it != end; ++it)
				if (it->second == index) {
					lookup.erase(it);
					break;
				}
			slot.active = slot.dirty = false;
			if (slot.lastUse <= completed)
				free.push_back(index);
			else
				slot.retired = true;
		}

		[[nodiscard]] bool Evict() noexcept
		{
			Word victim = kMissing;
			for (Word i = 0; i < slots.size(); ++i) {
				const auto& candidate = slots[i];
				if (candidate.active && candidate.lastUse <= completed &&
				    (victim == kMissing || candidate.lastUse < slots[victim].lastUse ||
				     (candidate.lastUse == slots[victim].lastUse && candidate.version < slots[victim].version)))
					victim = i;
			}
			if (victim == kMissing)
				return false;
			Retire(victim);
			return true;
		}

		Serial device{}, table{}, nextVersion{ 1 }, completed{}, lastRecorded{};
		std::vector<Slot> slots;
		std::vector<Constants> payloads;
		std::vector<Word> free;
		std::unordered_multimap<Serial, Word> lookup;
	};
}
