#pragma once

// window.hpp - Everything related to finding, filtering, and messing with
// other people's windows. The name "window.hpp" is innocent. The contents
// are not.

#include <Windows.h>
#include <dwmapi.h>
#include <string>
#include <vector>
#include <cstdint>

namespace sl::window {

enum class State : uint8_t { normal, minimized, cloaked };

struct Info {
    HWND         hwnd;
    std::wstring title;
    std::wstring class_name;
    std::wstring exe_name;
    DWORD        pid;
    State        state          = State::normal;
    bool         visible        = false;
    bool         protected_    = false;  // trailing underscore because C++ hates us
};

std::vector<Info> list(bool include_minimized = true);

// Interactive TUI picker with ANSI colors, tabs, filtering, the works.
// We rewrote this 3 times. First version just dumped everything at once.
// User said "this UX is terrible". They were right.
HWND pick(bool include_minimized = true);

HWND find_by_title(std::wstring_view partial, bool include_minimized = true);

bool is_capture_protected(HWND hwnd);

bool is_minimized(HWND hwnd);

// Uses DWMWA_EXTENDED_FRAME_BOUNDS to get the actual visible rect,
// not the inflated one with Win11's invisible shadow borders.
// GetWindowRect lies. DWM tells the truth. Learned this at 125% DPI
// when the overlay was off by 6px in every direction.
bool get_window_screen_rect(HWND hwnd, RECT* out);

// Pre-flight check: will WGC accept this HWND at all?
// Saves us from cryptic 0x80070057 errors.
bool is_capturable_target(HWND hwnd, std::wstring* reason);

// The classic AttachThreadInput trick to bypass foreground lock.
// Used ONLY by the visual profile editor, never during capture.
// We considered not including this, but then the overlay couldn't
// get keyboard focus and the user couldn't press Enter to save. Soooo.
bool force_to_foreground(HWND hwnd);

// Stealth capture state machine. The idea:
// 1. stealth_show: un-minimize (or un-hide) the window to a position
//    WAY off screen (-8000,-8000) where no monitor will ever be
// 2. WGC captures it while it's technically "visible" but invisible
// 3. stealth_hide: put it back exactly how we found it
//
// We tried DWM cloaking (DWMWA_CLOAK) first - cleaner in theory because
// the window is invisible but still composited. WGC rejected cloaked
// windows with E_INVALIDARG. Of course it did.
//
// We also tried ITaskbarList::DeleteTab to suppress the taskbar flash.
// That ALSO broke WGC because removing the Shell tab invalidates some
// internal ID that the capture pipeline needs. Can't have nice things.
//
// What we DO use: DWMWA_TRANSITIONS_FORCEDISABLED to kill the Win11
// minimize/restore animation. Without this, you'd see the window briefly
// "fly" out of the taskbar even though it lands off-screen. With it,
// the state change is instantaneous. No animation, no flash, no drama.
struct StealthState {
    HWND             hwnd                  = nullptr;
    bool             active                = false;
    bool             was_minimized         = false;
    bool             was_hidden            = false;
    WINDOWPLACEMENT  placement{};
    RECT             orig_rect{};
    bool             have_orig_rect        = false;
    bool             transitions_disabled  = false;
};

StealthState stealth_show(HWND hwnd);
void         stealth_hide(HWND hwnd, const StealthState& state);

} // namespace sl::window
