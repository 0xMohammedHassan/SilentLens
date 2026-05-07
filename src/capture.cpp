// capture.cpp - The "fancy screenshot" part of the Vx-underground idea.
//
// Uses Windows.Graphics.Capture (WGC) which composites through the GPU.
// No BitBlt, no PrintWindow, no GDI at all. Microsoft shipped this as part
// of their "let apps do screen sharing" API, but it turns out it's also
// great for... other purposes. Who knew?
//
// Fun fact: WGC is the same pipeline that Win+Shift+S (Snipping Tool) uses.
// So if you trust Snipping Tool, you should trust us. Right? ...Right?

#include "capture.hpp"

#include <windows.graphics.capture.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <stdexcept>
#include <thread>
#include <chrono>
#include <iostream>
#include <sstream>
#include <string>

#include <winrt/Windows.Foundation.Metadata.h>

namespace sl::capture {

// Build an error message with the hex HRESULT so the user can google it
static std::string hr_msg(const char* context, HRESULT hr)
{
    std::ostringstream os;
    os << context << " (HRESULT 0x" << std::hex << static_cast<unsigned long>(hr) << ")";
    return os.str();
}

winrt::Windows::Graphics::Imaging::SoftwareBitmap
grab(HWND hwnd, const sl::util::D3DContext& d3d)
{
    namespace wgc = winrt::Windows::Graphics::Capture;
    namespace wgd = winrt::Windows::Graphics::DirectX;

    // ---------------------------------------------------------------
    // Step 1: Get the COM interop factory.
    // This is the bridge between old-school HWND-based Win32 and the
    // shiny new WinRT world. Microsoft really said "here, glue these
    // two together yourself" lol
    //
    // E_NOINTERFACE here means WGC isn't supported on this OS build.
    // Requires Windows 10 1903+ (build 18362).
    // ---------------------------------------------------------------
    wgc::GraphicsCaptureItem item{ nullptr };
    try {
        auto factory = winrt::get_activation_factory<
            wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();

        HRESULT hr = factory->CreateForWindow(
            hwnd,
            winrt::guid_of<wgc::GraphicsCaptureItem>(),
            winrt::put_abi(item));

        if (FAILED(hr)) {
            if (hr == E_INVALIDARG) {
                throw std::runtime_error(
                    "Windows.Graphics.Capture refused this window (E_INVALIDARG). "
                    "It is likely a child or message-only window with no surface. "
                    "Pick a top-level window.");
            }
            if (hr == E_NOINTERFACE) {
                throw std::runtime_error(
                    "Windows.Graphics.Capture returned E_NOINTERFACE for this window. "
                    "This usually means the target app blocks WGC (e.g. some DRM-protected "
                    "or Electron apps), or the GPU driver doesn't support capture interop. "
                    "Try running on a machine with a real GPU and updated drivers.");
            }
            if (static_cast<unsigned long>(hr) == 0x8007005Aul) {
                throw std::runtime_error(
                    "Access denied creating capture item. The target may be running "
                    "elevated while this process is not.");
            }
            throw std::runtime_error(hr_msg(
                "CreateForWindow failed", hr));
        }
    }
    catch (const winrt::hresult_error& e) {
        if (e.code() == E_NOINTERFACE) {
            throw std::runtime_error(
                "IGraphicsCaptureItemInterop not available on this system. "
                "Windows.Graphics.Capture requires Windows 10 1903 (build 18362) or later "
                "with a GPU driver that supports DXGI 1.2+. If this is a VM or RDP session, "
                "WGC may not be available - try a physical machine with a real GPU.");
        }
        throw;
    }

    // ---------------------------------------------------------------
    // Step 2: Determine capture size.
    // Sometimes WGC reports zero size for windows that just got
    // un-minimized via our stealth trick. The window IS there, DWM
    // just hasn't finished compositing it yet.
    // ---------------------------------------------------------------
    auto size = item.Size();
    if (size.Width <= 0 || size.Height <= 0) {
        RECT wr{};
        if (GetWindowRect(hwnd, &wr)) {
            size.Width  = wr.right  - wr.left;
            size.Height = wr.bottom - wr.top;
        }
    }
    if (size.Width <= 0 || size.Height <= 0) {
        size.Width  = 800;
        size.Height = 600;
    }

    // ---------------------------------------------------------------
    // Step 3: Create the frame pool + capture session.
    // CreateFreeThreaded = no DispatcherQueue needed. We're not a UI
    // app, just a command-line tool. No event loop.
    //
    // E_NOINTERFACE here usually means the D3D device we created
    // doesn't support the WinRT interop interface. This happens on
    // VMs with basic display adapter, RDP sessions, or when the WARP
    // software rasterizer doesn't cut it.
    // ---------------------------------------------------------------
    wgc::Direct3D11CaptureFramePool pool{ nullptr };
    try {
        pool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
            d3d.winrt_device,
            wgd::DirectXPixelFormat::B8G8R8A8UIntNormalized,
            1,
            size);
    }
    catch (const winrt::hresult_error& e) {
        if (e.code() == E_NOINTERFACE) {
            throw std::runtime_error(
                "Direct3D11CaptureFramePool::CreateFreeThreaded returned E_NOINTERFACE. "
                "The D3D11 device doesn't support the WinRT capture interop. "
                "This typically happens on: (1) VMs with no GPU passthrough, "
                "(2) Remote Desktop sessions, (3) machines with outdated/basic display "
                "drivers, or (4) WARP software renderer. "
                "Try on a physical machine with a dedicated/integrated GPU and "
                "up-to-date drivers.");
        }
        throw std::runtime_error(hr_msg(
            "CreateFreeThreaded failed", e.code()));
    }

    wgc::GraphicsCaptureSession session{ nullptr };
    try {
        session = pool.CreateCaptureSession(item);
    }
    catch (const winrt::hresult_error& e) {
        pool.Close();
        if (e.code() == E_NOINTERFACE) {
            throw std::runtime_error(
                "CreateCaptureSession returned E_NOINTERFACE. "
                "The capture item is incompatible with the D3D device. "
                "This can happen when the target window belongs to a different "
                "desktop or session, or when the display adapter changed.");
        }
        throw std::runtime_error(hr_msg(
            "CreateCaptureSession failed", e.code()));
    }

    // ---------------------------------------------------------------
    // Step 4: Configure session and capture one frame.
    // ---------------------------------------------------------------

    // Disable the yellow "you're being recorded!" border.
    // Only works on Win11 22H2+. On older builds this property doesn't
    // exist so we check first. The whole point is being silent.
    try {
        if (winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
                L"Windows.Graphics.Capture.GraphicsCaptureSession",
                L"IsBorderRequired")) {
            session.IsBorderRequired(false);
        }
    } catch (...) {
        // Not critical - just means the yellow border shows for a frame
    }

    // Also hide the cursor from the capture.
    try {
        if (winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
                L"Windows.Graphics.Capture.GraphicsCaptureSession",
                L"IsCursorCaptureEnabled")) {
            session.IsCursorCaptureEnabled(false);
        }
    } catch (...) {
        // Not critical either
    }

    session.StartCapture();

    // Poll for a frame. We give DWM up to 3 full seconds (60 * 50ms).
    // For stealth captures of hidden windows, the first few attempts often
    // return null because DWM hasn't finished compositing the window we
    // just secretly un-minimized off-screen. 350ms isn't always enough.
    // We tried 20 attempts first (1 second) but hidden Notepad sometimes
    // needs a good 2 seconds to render. 60 attempts fixed it.
    wgc::Direct3D11CaptureFrame frame{ nullptr };
    for (int attempt = 0; attempt < 60; ++attempt) {
        try {
            frame = pool.TryGetNextFrame();
        } catch (...) {
            // Transient failure, keep trying
        }
        if (frame)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    session.Close();
    pool.Close();

    if (!frame)
        throw std::runtime_error(
            "No frame received from capture session within 3 seconds. "
            "The target may be hidden with no DWM composition, or running "
            "elevated, or have SetWindowDisplayAffinity protection.");

    // ---------------------------------------------------------------
    // Step 5: Convert the D3D texture to a SoftwareBitmap for OCR.
    // ---------------------------------------------------------------
    try {
        return sl::util::texture_to_bitmap(frame.Surface(), d3d.device.Get());
    }
    catch (const winrt::hresult_error& e) {
        throw std::runtime_error(hr_msg(
            "Failed to convert captured frame to bitmap", e.code()));
    }
}

} // namespace sl::capture
