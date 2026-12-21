#pragma once

#include "IdentityMaterial.h"

#include <d3d11shader.h>
#include <d3dcompiler.h>
#include <string_view>
#include <wrl/client.h>

namespace PbrMaterialVs
{
	inline bool ReadsOnlyTexcoord(std::string_view text)
	{
		bool declared = false, consumed = false;
		while (!text.empty()) {
			const auto newline = text.find('\n');
			auto line = text.substr(0, newline);
			text = newline == text.npos ? std::string_view{} : text.substr(newline + 1);
			const auto first = line.find_first_not_of(" \t\r");
			if (first == line.npos)
				continue;
			line.remove_prefix(first);
			const auto lineEnd = line.find_last_not_of(" \t\r");
			line = line.substr(0, lineEnd + 1);
			if (line.starts_with("//"))
				continue;
			if (line.starts_with("dcl_constantbuffer CB1[")) {
				if (declared || line != "dcl_constantbuffer CB1[3], immediateIndexed")
					return false;
				declared = true;
				continue;
			}
			for (auto use = line.find("cb1["); use != line.npos; use = line.find("cb1[", use + 1)) {
				if (line.substr(use, 6) != "cb1[2]")
					return false;
				consumed = true;
			}
		}
		return declared && consumed;
	}

	inline bool CertifyInstructions(const void* bytes, std::size_t size)
	{
		Microsoft::WRL::ComPtr<ID3DBlob> text;
		if (!bytes || !size || FAILED(D3DDisassemble(bytes, size, 0, nullptr, text.GetAddressOf())) || !text)
			return false;
		return ReadsOnlyTexcoord({ static_cast<const char*>(text->GetBufferPointer()), text->GetBufferSize() });
	}

	inline bool ReflectLayout(ID3D11ShaderReflection& reflection)
	{
		if (reflection.GetNumInterfaceSlots() != 0)
			return false;
		D3D11_SHADER_INPUT_BIND_DESC binding{};
		if (FAILED(reflection.GetResourceBindingDescByName("PerMaterial", &binding)) ||
			binding.Type != D3D_SIT_CBUFFER || binding.BindPoint != slot || binding.BindCount != 1)
			return false;
		auto* buffer = reflection.GetConstantBufferByName("PerMaterial");
		D3D11_SHADER_BUFFER_DESC desc{};
		if (!buffer || FAILED(buffer->GetDesc(&desc)) || desc.Type != D3D_CT_CBUFFER || desc.Size != occupiedBytes)
			return false;
		bool texcoordUsed = false;
		for (UINT n = 0; n < desc.Variables; ++n) {
			auto* var = buffer->GetVariableByIndex(n);
			D3D11_SHADER_VARIABLE_DESC field{};
			if (!var || FAILED(var->GetDesc(&field)))
				return false;
			if ((field.uFlags & D3D_SVF_USED) == 0)
				continue;
			auto* type = var->GetType();
			D3D11_SHADER_TYPE_DESC component{};
			if (texcoordUsed || !field.Name || std::string_view(field.Name) != "TexcoordOffset" ||
				field.StartOffset != constantWord * sizeof(float) || field.Size != sizeof(Transform) ||
				!type || FAILED(type->GetDesc(&component)) || component.Class != D3D_SVC_VECTOR ||
				component.Type != D3D_SVT_FLOAT || component.Rows != 1 || component.Columns != 4 ||
				component.Elements || component.Members)
				return false;
			texcoordUsed = true;
		}
		return texcoordUsed;
	}

}
