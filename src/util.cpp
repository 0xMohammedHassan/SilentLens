// util.cpp - D3D11 device creation and texture-to-bitmap conversion.
//
// We need a D3D11 device for WGC because it captures into GPU textures.
// The device is created once and reused for all captures. We try hardware
// first, fall back to WARP (software renderer) if no GPU is available.
//
// The tricky part: WGC needs a WinRT IDirect3DDevice wrapper around
// our native ID3D11Device. That's what CreateDirect3D11DeviceFromDXGIDevice
// does. If THAT fails with E_NOINTERFACE, the machine probably can't do
// WGC at all (VM, RDP, ancient driver).

#include "util.hpp"

#include <Windows.Graphics.DirectX.Direct3D11.interop.h>
#include <winrt/Windows.Foundation.h>

#include <robuffer.h>
#include <stdexcept>
#include <sstream>
#include <iostream>

MIDL_INTERFACE("5b0d3235-4dba-4d44-865e-8f1d0e4fd04d")
IMemoryBufferByteAccess : public IUnknown
{
    virtual HRESULT STDMETHODCALLTYPE GetBuffer(
        BYTE** value,
        UINT32* capacity) = 0;
};

namespace sl::util {

static std::string hr_msg(const char* context, HRESULT hr)
{
    std::ostringstream os;
    os << context << " (HRESULT 0x" << std::hex << static_cast<unsigned long>(hr) << ")";
    return os.str();
}

D3DContext create_d3d11_device()
{
    D3DContext ctx{};

    const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0 };
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;

    bool using_warp = false;
    HRESULT hr = D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        flags,
        levels,
        _countof(levels),
        D3D11_SDK_VERSION,
        ctx.device.GetAddressOf(),
        nullptr,
        ctx.context.GetAddressOf());

    if (FAILED(hr)) {
        // No hardware GPU (VM, RDP, basic display adapter) - try WARP.
        // WARP is Microsoft's software rasterizer. Slow but functional.
        // However, WGC sometimes doesn't work with WARP devices.
        using_warp = true;
        hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_WARP,
            nullptr,
            flags,
            levels,
            _countof(levels),
            D3D11_SDK_VERSION,
            ctx.device.GetAddressOf(),
            nullptr,
            ctx.context.GetAddressOf());
    }

    if (FAILED(hr))
        throw std::runtime_error(hr_msg(
            "D3D11CreateDevice failed (both hardware and WARP). "
            "No usable GPU or software renderer available", hr));

    // Get the DXGI device interface from our D3D11 device
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgi;
    hr = ctx.device.As(&dxgi);
    if (FAILED(hr))
        throw std::runtime_error(hr_msg(
            "QueryInterface IDXGIDevice failed. The D3D device doesn't "
            "support DXGI - this shouldn't happen on any real system", hr));

    // Create the WinRT wrapper. This is the bridge that lets WGC use
    // our native D3D11 device. If this fails with E_NOINTERFACE, the
    // device doesn't support the WinRT interop required by WGC.
    winrt::com_ptr<::IInspectable> inspectable;
    hr = CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), inspectable.put());
    if (FAILED(hr)) {
        std::string msg =
            "CreateDirect3D11DeviceFromDXGIDevice failed. "
            "The D3D device doesn't support WinRT interop needed by "
            "Windows.Graphics.Capture. ";
        if (using_warp) {
            msg += "Running on WARP (software renderer) which has limited "
                   "WGC support. Try a machine with a real GPU.";
        } else {
            msg += "Try updating your GPU drivers, or check if you're "
                   "running in a VM/RDP session without GPU passthrough.";
        }
        throw std::runtime_error(hr_msg(msg.c_str(), hr));
    }

    try {
        ctx.winrt_device = inspectable.as<
            winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice>();
    }
    catch (const winrt::hresult_error& e) {
        std::string msg =
            "Failed to get IDirect3DDevice from WinRT wrapper. ";
        if (using_warp) {
            msg += "WARP device may not support full WGC interop. "
                   "Try a machine with a hardware GPU.";
        } else {
            msg += "GPU driver may be outdated or incompatible. "
                   "Update your display drivers.";
        }
        throw std::runtime_error(hr_msg(msg.c_str(), e.code()));
    }

    if (using_warp) {
        // Warn but don't fail - WARP sometimes works for capture
        std::wcerr << L"[SilentLens] Warning: using WARP software renderer "
                      L"(no hardware GPU detected). Capture may fail.\n";
    }

    return ctx;
}

winrt::Windows::Graphics::Imaging::SoftwareBitmap
texture_to_bitmap(
    const winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DSurface& surface,
    ID3D11Device* device)
{
    auto access = surface.as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();

    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    winrt::check_hresult(access->GetInterface(IID_PPV_ARGS(texture.GetAddressOf())));

    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);

    D3D11_TEXTURE2D_DESC staging_desc = desc;
    staging_desc.Usage          = D3D11_USAGE_STAGING;
    staging_desc.BindFlags      = 0;
    staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    staging_desc.MiscFlags      = 0;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
    winrt::check_hresult(device->CreateTexture2D(&staging_desc, nullptr, staging.GetAddressOf()));

    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
    device->GetImmediateContext(ctx.GetAddressOf());
    ctx->CopyResource(staging.Get(), texture.Get());

    D3D11_MAPPED_SUBRESOURCE mapped{};
    winrt::check_hresult(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped));

    const int32_t w = static_cast<int32_t>(desc.Width);
    const int32_t h = static_cast<int32_t>(desc.Height);

    auto bitmap = winrt::Windows::Graphics::Imaging::SoftwareBitmap(
        winrt::Windows::Graphics::Imaging::BitmapPixelFormat::Bgra8, w, h,
        winrt::Windows::Graphics::Imaging::BitmapAlphaMode::Premultiplied);

    {
        auto buf = bitmap.LockBuffer(winrt::Windows::Graphics::Imaging::BitmapBufferAccessMode::Write);
        auto ref = buf.CreateReference();

        winrt::com_ptr<::IMemoryBufferByteAccess> raw;
        winrt::check_hresult(ref.as<::IUnknown>()->QueryInterface(
            __uuidof(::IMemoryBufferByteAccess), raw.put_void()));

        BYTE* dst = nullptr;
        UINT32 dst_len = 0;
        winrt::check_hresult(raw->GetBuffer(&dst, &dst_len));

        const auto src = static_cast<const uint8_t*>(mapped.pData);
        const uint32_t row_bytes = desc.Width * 4;
        for (uint32_t y = 0; y < desc.Height; ++y)
            memcpy(dst + y * row_bytes, src + y * mapped.RowPitch, row_bytes);
    }

    ctx->Unmap(staging.Get(), 0);
    return bitmap;
}

} // namespace sl::util
