#pragma once

// overlay.hpp - Visual region editor for building capture profiles.
//
// Think Camtasia's region selector but jankier and for espionage.
// The user sees a dim transparent overlay on top of the target window,
// draws rectangles, names them, and saves as JSON. The percentages
// mean the profile works at any resolution.
//
// We tried UpdateLayeredWindow with per-pixel alpha first. That was
// a nightmare - 200 lines of PARGB bitmap management for something
// that SetLayeredWindowAttributes does in one call. Lesson learned:
// always try the simple thing first.

#include <Windows.h>
#include <string>

namespace sl::overlay {

// Enters a modal message loop. Returns true if the user saved, false if
// they pressed Esc. Your main thread is blocked until this returns.
// Yes it's modal. No we don't feel bad about it.
bool run_editor(HWND target, const std::wstring& save_path);

} // namespace sl::overlay
