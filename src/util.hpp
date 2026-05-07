#pragma once

#include <d3d11.h>
#include <dxgi.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <winrt/Windows.Graphics.Imaging.h>

#include <wrl/client.h>
#include <utility>

namespace sl::util {

struct D3DContext {
    Microsoft::WRL::ComPtr<ID3D11Device>        device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext>  context;
    winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice winrt_device{ nullptr };
};

D3DContext create_d3d11_device();

winrt::Windows::Graphics::Imaging::SoftwareBitmap
texture_to_bitmap(
    const winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DSurface& surface,
    ID3D11Device* device);

} // namespace sl::util
