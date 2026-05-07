#pragma once

// The whole point of this project: use WinRT's GPU-accelerated
// Windows.Graphics.Capture instead of the ancient BitBlt/PrintWindow path.
// Vx-underground said "I think I can take a fancy screenshot of an
// application using WinRT then OCR it" and here we are.

#include "util.hpp"

#include <Windows.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.Imaging.h>

namespace sl::capture {

// Give me an HWND, I give you a SoftwareBitmap. That's it. That's the tweet.
// Internally this spins up a full D3D11 capture session, grabs exactly one
// frame, tears everything down and hands you the pixels. Very polite.
winrt::Windows::Graphics::Imaging::SoftwareBitmap
grab(HWND hwnd, const sl::util::D3DContext& d3d);

} // namespace sl::capture
