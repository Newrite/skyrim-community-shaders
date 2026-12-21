		// Windows 19041.5794 native Query and Predicate interface templates.
		constexpr std::array<std::uintptr_t, 9> kQueryRvas{
			0xC340, 0xA7C0, 0xA7E0, 0xA380, 0xE5A00, 0xEB8C0, 0xED270, 0x546F0, 0xE56B0
		};
		constexpr std::array<std::uintptr_t, 9> kPredicateRvas{
			0xC340, 0xA7C0, 0xA7E0, 0xE5830, 0xE5A00, 0xECDC0, 0xEE750, 0x546F0, 0xE56B0
		};
		constexpr std::uintptr_t kQueryTableRva = 0x1CC118;
		constexpr std::uintptr_t kPredicateTableRva = 0x1D40E8;
		constexpr std::array<unsigned char, 36> kQueryDescBytes{
			0x0F, 0xBE, 0x81, 0x90, 0x00, 0x00, 0x00, 0x89, 0x44, 0x24, 0x08, 0x0F,
			0xB6, 0x81, 0x8C, 0x00, 0x00, 0x00, 0xD1, 0xE8, 0x83, 0xE0, 0x01, 0x89,
			0x44, 0x24, 0x0C, 0x48, 0x8B, 0x44, 0x24, 0x08, 0x48, 0x89, 0x02, 0xC3,
		};
		constexpr std::array<unsigned char, 54> kQueryGetDeviceBytes{
			0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B,
			0x41, 0x58, 0x48, 0x8B, 0xFA, 0x48, 0x8B, 0x98, 0x90, 0x04, 0x00, 0x00,
			0x48, 0x8B, 0xCB, 0x48, 0x8B, 0x03, 0x48, 0x8B, 0x40, 0x08, 0xFF, 0x15,
			0xB0, 0x7D, 0x1D, 0x00, 0x48, 0x89, 0x1F, 0x48, 0x8B, 0x5C, 0x24, 0x30,
			0x48, 0x83, 0xC4, 0x20, 0x5F, 0xC3,
		};
		constexpr std::array<unsigned char, 5> kPredicateGetDeviceBytes{
			0xE9, 0x4B, 0x4B, 0xF2, 0xFF,
		};
		bool KnownQueryTable(void** table, std::uintptr_t base, bool predicate) noexcept
		{
			const auto& slots = predicate ? kPredicateRvas : kQueryRvas;
			for (std::size_t i = 0; i < slots.size(); ++i)
				if (reinterpret_cast<std::uintptr_t>(table[i]) != base + slots[i])
					return false;
			return true;
		}

		template <std::size_t N>
		bool QueryCodeMatches(std::uintptr_t base, std::uintptr_t rva,
		    const std::array<unsigned char, N>& bytes) noexcept
		{
			return std::memcmp(reinterpret_cast<const void*>(base + rva), bytes.data(), bytes.size()) == 0;
		}

		bool KnownQueryCode(std::uintptr_t base, bool predicate) noexcept
		{
			return QueryCodeMatches(base, kQueryRvas[8], kQueryDescBytes) &&
			       QueryCodeMatches(base, kQueryRvas[3], kQueryGetDeviceBytes) &&
			       (!predicate || QueryCodeMatches(base, kPredicateRvas[3], kPredicateGetDeviceBytes));
		}

		bool CaptureKnownQueryTables(const Endpoints& candidate) noexcept
		{
			// Only the embedded factory path has the exact system image and executable tables certified.
			if (!candidate.embeddedContext)
				return false;
			const auto base = reinterpret_cast<std::uintptr_t>(candidate.module);
			for (const bool predicate : { false, true }) {
				auto** table = reinterpret_cast<void**>(base + (predicate ? kPredicateTableRva : kQueryTableRva));
				SpanWitness span;
				if (!ReadImageSpan(table, kQueryRvas.size() * sizeof(void*), candidate.module, span) ||
				    !KnownQueryTable(table, base, predicate))
					return false;
			}
			return SafeRange(reinterpret_cast<const void*>(base + kQueryRvas[8]), kQueryDescBytes.size(), candidate.module, true) &&
			       SafeRange(reinterpret_cast<const void*>(base + kQueryRvas[3]), kQueryGetDeviceBytes.size(), candidate.module, true) &&
			       SafeRange(reinterpret_cast<const void*>(base + kPredicateRvas[3]), kPredicateGetDeviceBytes.size(), candidate.module, true) &&
			       KnownQueryCode(base, true);
		}

		Query ClassifyForEndpoint(ID3D11Asynchronous* query) noexcept
		{
			if (!query || !endpoints.queryTemplatesCaptured)
				return Classify(query);
			const auto base = reinterpret_cast<std::uintptr_t>(endpoints.module);
			auto** table = Table(query);
			const auto address = reinterpret_cast<std::uintptr_t>(table);
			const bool predicate = address == base + kPredicateTableRva;
			if (address != base + kQueryTableRva && !predicate)
				return Classify(query);
			if (!KnownQueryTable(table, base, predicate) || !KnownQueryCode(base, predicate))
				return {};

			// Both exact tables expose ID3D11Query on this same interface address.
			// GetDevice and GetDesc are read dynamically from the live query, not cached by address.
			auto* typed = static_cast<ID3D11Query*>(query);
			ComPtr<ID3D11Device> owner;
			typed->GetDevice(owner.GetAddressOf());
			if (owner.Get() != endpoints.device)
				return {};
			D3D11_QUERY_DESC description{};
			typed->GetDesc(&description);
			const auto kind = ClassifyKind(description.Query);
			if (kind == QueryKind::Sensitive) {
				// Preserve canonical COM identity and a strong reference for paired sensitive queries.
				for (const auto slot : { 0u, 1u, 2u }) {
					EntryProof proof;
					if (!CaptureNativeEntry(table[slot], endpoints.module, proof))
						return {};
				}
				Query result;
				if (FAILED(typed->QueryInterface(IID_PPV_ARGS(result.identity.GetAddressOf()))) ||
				    !QueryIdentity(typed, result.identity.Get()))
					return {};
				result.kind = kind;
				return result;
			}
			return { {}, kind, query };
		}
