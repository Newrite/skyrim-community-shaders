#include "LabDepthSource.h"

namespace LabDepth
{
	bool PrepassSource::Publish(LabDepthPolicy::ViewStamp stamp, ID3D11ShaderResourceView* originalCopy,
		ID3D11DepthStencilView* liveMain, bool worldView)
	{
		Clear();
		if (!originalCopy || !liveMain || !stamp.Valid() || !worldView)
			return false;

		D3D11_SHADER_RESOURCE_VIEW_DESC view{};
		originalCopy->GetDesc(&view);
		if (view.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D ||
			view.Format != DXGI_FORMAT_R24_UNORM_X8_TYPELESS ||
			view.Texture2D.MostDetailedMip != 0)
			return false;

		Microsoft::WRL::ComPtr<ID3D11Resource> copyResource, mainResource;
		originalCopy->GetResource(copyResource.GetAddressOf());
		liveMain->GetResource(mainResource.GetAddressOf());
		Microsoft::WRL::ComPtr<IUnknown> copyIdentity, mainIdentity;
		Microsoft::WRL::ComPtr<ID3D11Texture2D> copyTexture, mainTexture;
		if (!copyResource || !mainResource ||
			FAILED(copyResource.As(&copyIdentity)) || FAILED(mainResource.As(&mainIdentity)) ||
			FAILED(copyResource.As(&copyTexture)) || FAILED(mainResource.As(&mainTexture)))
			return false;

		D3D11_TEXTURE2D_DESC texture{}, main{};
		copyTexture->GetDesc(&texture);
		mainTexture->GetDesc(&main);
		if (!texture.Width || !texture.Height || texture.Width != main.Width || texture.Height != main.Height ||
			main.SampleDesc.Count != 1)
			return false;
		if (!LabDepthPolicy::MayReadPrepass(stamp, stamp, true, worldView,
				copyIdentity.Get() != mainIdentity.Get(), texture.SampleDesc.Count == 1 && texture.ArraySize == 1))
			return false;

		published = stamp;
		source = originalCopy;
		return true;
	}

	ID3D11ShaderResourceView* PrepassSource::Acquire(LabDepthPolicy::ViewStamp stamp, bool beforeOpaque, bool worldView) const noexcept
	{
		return LabDepthPolicy::MayReadPrepass(published, stamp, beforeOpaque, worldView, true, true) ? source.Get() : nullptr;
	}

	void PrepassSource::Clear() noexcept
	{
		published = {};
		source.Reset();
	}
}
