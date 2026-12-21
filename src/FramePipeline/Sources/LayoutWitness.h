#pragma once

struct ID3D11Device;
struct ID3D11Multithread;

namespace FramePipeline::Sources::Detail
{
	bool InstallLayoutWitness() noexcept;
	void StageLayoutWitness(ID3D11Device*, ID3D11Multithread*, void* nativeCreate) noexcept;
	void RevokeLayoutWitness() noexcept;
}
