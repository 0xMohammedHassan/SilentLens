// window.cpp - Window enumeration, filtering, stealth, and a surprisingly
// nice TUI picker that took way too long to get right.
//
// This file contains the most Win32 API abuse per line of code in the project.
// If Raymond Chen saw this he'd either be proud or horrified. Probably both.

#include "window.hpp"

#include <Psapi.h>

#include <algorithm>
#include <cwctype>
#include <iostream>

#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "psapi.lib")

namespace sl::window {

// Windows we never want to show in the picker. These are shell infrastructure,
// not real app windows. You can't capture them and even if you could, you'd
// get garbage. Trust me, we tried.
static const wchar_t* system_classes[] = {
    L"Progman", L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd",
    L"DV2ControlHost", L"Windows.UI.Core.CoreWindow",
    L"ApplicationFrameWindow", L"WorkerW", L"Button",
    L"tooltips_class32", L"ForegroundStaging",
    L"EdgeUiInputTopWndClass", L"NarratorHelperWindow",
    L"GDI+ Window",      // this one caused us SO much pain, see capture.cpp
    nullptr
};

// EXEs that spawn windows but aren't "real" apps you'd want to capture.
// This list grew every time we tested on a new machine and found random
// system crap polluting the picker. The Wacom and Nahimic entries are
// from the dev's actual laptop lol
static const wchar_t* blocked_exes_lower[] = {
    L"tabtip.exe",
    L"textinputhost.exe",
    L"livecaptions.exe",
    L"shellexperiencehost.exe",
    L"searchhost.exe",
    L"searchapp.exe",
    L"widgets.exe",
    L"widgetservice.exe",
    L"startmenuexperiencehost.exe",
    L"systemsettings.exe",
    L"applicationframehost.exe",
    L"shelldispatch.exe",
    L"wacom_tablet.exe",     // yes, really. it spawns a hidden top-level window
    L"wacomhost.exe",        // ...and another one
    L"nahimicservice.exe",   // audio driver that thinks it needs a window??
    L"nahimic3.exe",
    L"runtimebroker.exe",
    L"yourphone.exe",
    L"phonelink.exe",        // same app, Microsoft just renamed it
    L"useroobebroker.exe",
    L"lockapp.exe",
    nullptr
};

static std::wstring to_lower(std::wstring s);

static bool is_system_class(const std::wstring& cls)
{
    const std::wstring low = to_lower(cls);

    for (int i = 0; system_classes[i]; ++i) {
        if (low == to_lower(system_classes[i]))
            return true;
    }

    // Substring matches for stuff that varies. "GDI+ Window (taskmgr.exe)"
    // is a real class name Windows creates. Why? Ask Microsoft.
    if (low.find(L"gdi+") != std::wstring::npos)
        return true;
    if (low.find(L"broadcastlistener") != std::wstring::npos)
        return true;

    return false;
}

static std::wstring to_lower(std::wstring s)
{
    for (auto& ch : s)
        ch = static_cast<wchar_t>(towlower(ch));
    return s;
}

static std::wstring exe_basename_for_pid(DWORD pid)
{
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h)
        return {};

    wchar_t path[MAX_PATH * 2]{};
    DWORD n = MAX_PATH * 2;
    std::wstring result;
    if (GetModuleFileNameExW(h, nullptr, path, n)) {
        wchar_t* slash = wcsrchr(path, L'\\');
        result = slash ? std::wstring(slash + 1) : std::wstring(path);
    }
    CloseHandle(h);
    return to_lower(result);
}

static bool is_blocked_exe(const std::wstring& exe_lower)
{
    if (exe_lower.empty())
        return false;
    for (int i = 0; blocked_exes_lower[i]; ++i) {
        if (exe_lower == blocked_exes_lower[i])
            return true;
    }
    return false;
}

static bool is_cloaked(HWND hwnd)
{
    // UWP apps can be "cloaked" = still technically alive but completely
    // invisible and suspended. WGC can't capture these either.
    DWORD cloaked = 0;
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked,                   sizeof(cloaked))))
        return false;
    return cloaked != 0;
}

struct EnumCtx {
    std::vector<Info>* vec;
    bool               include_minimized;
};

static BOOL CALLBACK enum_proc(HWND hwnd, LPARAM lp)
{
    auto* ctx = reinterpret_cast<EnumCtx*>(lp);

    wchar_t title[512]{};
    int len = GetWindowTextW(hwnd, title, _countof(title));
    if (len == 0)
        return TRUE;       // no title = not interesting

    wchar_t cls[256]{};
    GetClassNameW(hwnd, cls, _countof(cls));

    if (is_system_class(cls))
        return TRUE;

    if (is_cloaked(hwnd))
        return TRUE;

    // WS_EX_TOOLWINDOW = floating palettes, tooltips, etc. Not apps.
    LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (exStyle & WS_EX_TOOLWINDOW)
        return TRUE;

    // Owned windows are popups/dialogs, not top-level app windows
    if (GetWindow(hwnd, GW_OWNER) != nullptr)
        return TRUE;

    bool minimized = IsIconic(hwnd) != 0;
    if (minimized && !ctx->include_minimized)
        return TRUE;

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);

    std::wstring exe = exe_basename_for_pid(pid);
    if (is_blocked_exe(exe))
        return TRUE;

    // Zero-size windows that aren't minimized = invisible helper windows
    RECT r{};
    GetWindowRect(hwnd, &r);
    if (!minimized && (r.right - r.left <= 0 || r.bottom - r.top <= 0))
        return TRUE;

    Info info;
    info.hwnd       = hwnd;
    info.title      = title;
    info.class_name = cls;
    info.exe_name   = exe;
    info.pid        = pid;
    info.state      = minimized ? State::minimized : State::normal;
    info.visible    = IsWindowVisible(hwnd) != 0;
    info.protected_ = is_capture_protected(hwnd);

    ctx->vec->push_back(std::move(info));
    return TRUE;
}

std::vector<Info> list(bool include_minimized)
{
    std::vector<Info> result;
    result.reserve(64);
    EnumCtx ctx{ &result, include_minimized };
    EnumWindows(enum_proc, reinterpret_cast<LPARAM>(&ctx));
    return result;
}

// --------------------------------------------------------------------------
// Console output helper. WriteConsoleW only works when stdout is a real
// console. If someone redirects our output, we fall back to WriteFile
// with manual UTF-8 conversion. We learned this when the picker
// spit mojibake into a pipe.
// --------------------------------------------------------------------------

static void write_w(HANDLE h, std::wstring_view text)
{
    if (h == INVALID_HANDLE_VALUE || !h)
        return;
    DWORD written = 0;
    if (WriteConsoleW(h, text.data(), static_cast<DWORD>(text.size()), &written, nullptr))
        return;

    // Fallback: manual UTF-8 for redirected stdout
    int n = WideCharToMultiByte(CP_UTF8, 0, text.data(),
        static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0)
        return;
    std::string utf8(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(),
        static_cast<int>(text.size()), utf8.data(), n, nullptr, nullptr);
    DWORD wr = 0;
    WriteFile(h, utf8.data(), static_cast<DWORD>(utf8.size()), &wr, nullptr);
}

static bool read_console_line(std::wstring& out)
{
    HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
    if (h == INVALID_HANDLE_VALUE)
        return false;

    wchar_t buf[512]{};
    DWORD read = 0;
    if (!ReadConsoleW(h, buf, static_cast<DWORD>(std::size(buf)), &read, nullptr))
        return false;

    while (read > 0 && (buf[read - 1] == L'\n' || buf[read - 1] == L'\r'))
        --read;

    out.assign(buf, read);
    return true;
}

static std::wstring trunc_w(const std::wstring& s, size_t max_cols)
{
    if (s.size() <= max_cols)
        return s;
    if (max_cols < 4)
        return s.substr(0, max_cols);
    return s.substr(0, max_cols - 3) + L"...";
}

// =====================================================================
// Interactive TUI picker - version 3 (the one that doesn't suck)
//
// Uses ANSI escape codes, alternate screen buffer, raw console input.
// Two tabs: Visible and Hidden. Type-to-filter. PgUp/PgDn. The works.
//
// Version 1 was just "print all windows, type a number". User hated it.
// Version 2 added colors but still dumped everything at once. Nope.
// Version 3 is what you see now. It only took 3 rewrites.
// =====================================================================

namespace {

struct PickerCtx {
    std::vector<Info> visible;
    std::vector<Info> hidden;

    int          cursor      = 0;
    int          scroll      = 0;
    bool         show_hidden = false;
    std::wstring filter;
};

static std::vector<Info>& ctx_list(PickerCtx& ctx)
{
    return ctx.show_hidden ? ctx.hidden : ctx.visible;
}

static std::vector<size_t> filtered_indices(PickerCtx& ctx)
{
    std::vector<size_t> idx;
    auto& src = ctx_list(ctx);
    std::wstring f = to_lower(ctx.filter);

    for (size_t i = 0; i < src.size(); ++i) {
        if (f.empty()) {
            idx.push_back(i);
            continue;
        }
        std::wstring t = to_lower(src[i].title);
        const std::wstring& e = src[i].exe_name;
        if (t.find(f) != std::wstring::npos ||
            (!e.empty() && e.find(f) != std::wstring::npos))
            idx.push_back(i);
    }
    return idx;
}

static void render_picker(HANDLE hOut, PickerCtx& ctx)
{
    CONSOLE_SCREEN_BUFFER_INFO csbi{};
    if (!GetConsoleScreenBufferInfo(hOut, &csbi)) {
        csbi.srWindow.Top = 0; csbi.srWindow.Bottom = 24;
        csbi.srWindow.Left = 0; csbi.srWindow.Right = 119;
    }
    int rows = csbi.srWindow.Bottom - csbi.srWindow.Top + 1;
    int cols = csbi.srWindow.Right - csbi.srWindow.Left + 1;
    if (rows < 12) rows = 12;
    if (cols < 60) cols = 60;

    constexpr int header_h = 6;
    constexpr int footer_h = 3;
    int body_h = rows - header_h - footer_h;
    if (body_h < 5) body_h = 5;

    auto idx   = filtered_indices(ctx);
    int  total = static_cast<int>(idx.size());
    if (total == 0)
        ctx.cursor = 0;
    else {
        if (ctx.cursor < 0)        ctx.cursor = 0;
        if (ctx.cursor >= total)   ctx.cursor = total - 1;
    }
    if (ctx.cursor < ctx.scroll) ctx.scroll = ctx.cursor;
    if (ctx.cursor >= ctx.scroll + body_h) ctx.scroll = ctx.cursor - body_h + 1;
    if (ctx.scroll < 0) ctx.scroll = 0;

    std::wstring out;
    out.reserve(8192);

    // Clear screen + header
    out += L"\x1b[H\x1b[2J";
    out += L"\x1b[1;36m  SilentLens window picker\x1b[0m\n";

    int sep_w = (cols < 100 ? cols : 100) - 4;
    out += L"  ";
    for (int i = 0; i < sep_w; ++i) out += L'-';
    out += L"\n";

    // Tab bar - highlighted tab shows which list you're browsing
    {
        wchar_t buf[256];
        if (!ctx.show_hidden) {
            swprintf_s(buf,
                L"  \x1b[30;46m Visible (%zu) \x1b[0m  \x1b[2mHidden (%zu)\x1b[0m   \x1b[2m[Tab] toggle\x1b[0m\n",
                ctx.visible.size(), ctx.hidden.size());
        } else {
            swprintf_s(buf,
                L"  \x1b[2mVisible (%zu)\x1b[0m  \x1b[30;43m Hidden (%zu) \x1b[0m   \x1b[2m[Tab] toggle\x1b[0m\n",
                ctx.visible.size(), ctx.hidden.size());
        }
        out += buf;
    }

    // Filter prompt
    if (!ctx.filter.empty()) {
        out += L"  \x1b[33mfilter: ";
        out += ctx.filter;
        out += L"_\x1b[0m";
        wchar_t cnt[64];
        swprintf_s(cnt, L"   \x1b[2m(%d match%ls)\x1b[0m\n",
                   total, total == 1 ? L"" : L"es");
        out += cnt;
    } else {
        out += L"  \x1b[2mtype to filter, Backspace to edit\x1b[0m\n";
    }
    out += L"\n";

    // Window list
    auto& src = ctx_list(ctx);
    int title_w = cols - 32;
    if (title_w < 20) title_w = 20;

    for (int row = 0; row < body_h; ++row) {
        int li = ctx.scroll + row;
        if (li >= total) {
            out += L"\x1b[K\n";
            continue;
        }
        const Info& w  = src[idx[li]];
        bool        sel = (li == ctx.cursor);

        if (sel) out += L"\x1b[7m";   // reverse video for highlight

        wchar_t prefix[16];
        swprintf_s(prefix, L"  %3d  ", li);
        out += prefix;

        out += trunc_w(w.title, static_cast<size_t>(title_w));

        out += L"  \x1b[2m[";
        out += (w.exe_name.empty() ? std::wstring(L"?") : w.exe_name);
        out += L"]\x1b[0m";
        if (sel) out += L"\x1b[7m";

        if (w.state == State::minimized) out += L" \x1b[2m(min)\x1b[0m";
        if (w.protected_)                out += L" \x1b[31m(prot)\x1b[0m";

        if (sel) out += L"\x1b[0m";
        out += L"\x1b[K\n";
    }

    out += L"\n  \x1b[2m[Up/Down] move  [PgUp/PgDn] page  [Home/End] jump  [Tab] toggle hidden  [Enter] select  [Esc] cancel\x1b[0m\n";

    write_w(hOut, out);
}

// Fallback picker for when stdout isn't a real console (piped/redirected).
// Just dumps a numbered list and asks for input. Simple but functional.
static HWND pick_fallback(PickerCtx& ctx)
{
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);

    write_w(hOut, L"\n  Visible windows:\n\n");
    for (size_t i = 0; i < ctx.visible.size(); ++i) {
        auto& w   = ctx.visible[i];
        std::wstring line = L"  [" + std::to_wstring(i) + L"]  " + w.title;
        if (!w.exe_name.empty()) line += L"  [" + w.exe_name + L"]";
        if (w.state == State::minimized) line += L"  [min]";
        if (w.protected_) line += L"  [protected]";
        line += L"\n";
        write_w(hOut, line);
    }

    if (ctx.visible.empty()) {
        std::wcerr << L"[SilentLens] No visible windows.\n";
        return nullptr;
    }

    std::wstring prompt = L"\n  Choose window - enter index [0-" +
        std::to_wstring(ctx.visible.size() - 1) + L"]: ";
    write_w(hOut, prompt);

    std::wstring entered;
    if (!read_console_line(entered) || entered.empty()) {
        std::wcerr << L"[SilentLens] No selection.\n";
        return nullptr;
    }

    wchar_t* end = nullptr;
    unsigned long n = wcstoul(entered.c_str(), &end, 10);
    if (end == entered.c_str() || n >= ctx.visible.size()) {
        std::wcerr << L"[SilentLens] Invalid selection.\n";
        return nullptr;
    }
    return ctx.visible[n].hwnd;
}

} // namespace

HWND pick(bool include_minimized)
{
    auto all = list(true);
    if (all.empty()) {
        std::wcerr << L"[SilentLens] No windows found.\n";
        return nullptr;
    }

    PickerCtx ctx;
    for (auto& w : all) {
        bool is_visible_app = w.visible || w.state == State::minimized;
        if (is_visible_app) {
            if (!include_minimized && w.state == State::minimized)
                continue;
            ctx.visible.push_back(w);
        } else {
            ctx.hidden.push_back(w);
        }
    }

    HANDLE hIn  = GetStdHandle(STD_INPUT_HANDLE);
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);

    DWORD inMode = 0, outMode = 0;
    bool  is_console = (hIn != INVALID_HANDLE_VALUE) && (hOut != INVALID_HANDLE_VALUE)
                       && GetConsoleMode(hIn, &inMode)
                       && GetConsoleMode(hOut, &outMode);

    if (!is_console)
        return pick_fallback(ctx);

    // Save console state so we can restore it when done.
    // If we don't, the user's terminal is left in raw mode. Oops.
    UINT saved_out_cp = GetConsoleOutputCP();

    // Enable VT100 escape sequences for colors and cursor control
    DWORD new_out = outMode | ENABLE_VIRTUAL_TERMINAL_PROCESSING;
    if (!SetConsoleMode(hOut, new_out))
        return pick_fallback(ctx);

    // Raw input mode: no line buffering, no echo, just raw key events
    DWORD new_in = ENABLE_EXTENDED_FLAGS | ENABLE_WINDOW_INPUT;
    SetConsoleMode(hIn, new_in);
    SetConsoleOutputCP(CP_UTF8);

    // Switch to alternate screen buffer + hide cursor
    write_w(hOut, L"\x1b[?1049h\x1b[?25l");

    HWND result = nullptr;

    render_picker(hOut, ctx);

    INPUT_RECORD rec{};
    DWORD        n_read = 0;
    bool         running = true;

    while (running) {
        if (!ReadConsoleInputW(hIn, &rec, 1, &n_read)) break;
        if (n_read == 0) continue;

        if (rec.EventType == WINDOW_BUFFER_SIZE_EVENT) {
            render_picker(hOut, ctx);   // terminal resized, redraw
            continue;
        }
        if (rec.EventType != KEY_EVENT) continue;
        if (!rec.Event.KeyEvent.bKeyDown) continue;

        const WORD    vk    = rec.Event.KeyEvent.wVirtualKeyCode;
        const wchar_t ch    = rec.Event.KeyEvent.uChar.UnicodeChar;
        const DWORD   ctrl  = rec.Event.KeyEvent.dwControlKeyState;
        const bool    is_ctrl = (ctrl & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) != 0;

        if (is_ctrl && (ch == 3 || vk == 'C')) { running = false; break; }

        auto      idx   = filtered_indices(ctx);
        const int total = static_cast<int>(idx.size());

        bool changed = false;

        switch (vk) {
            case VK_UP:
                if (ctx.cursor > 0) { ctx.cursor--; changed = true; }
                break;
            case VK_DOWN:
                if (ctx.cursor + 1 < total) { ctx.cursor++; changed = true; }
                break;
            case VK_PRIOR:  // PgUp
                ctx.cursor = (std::max)(0, ctx.cursor - 10);
                changed = true;
                break;
            case VK_NEXT:   // PgDn
                ctx.cursor = (std::min)((std::max)(0, total - 1), ctx.cursor + 10);
                changed = true;
                break;
            case VK_HOME:
                ctx.cursor = 0;
                changed = true;
                break;
            case VK_END:
                ctx.cursor = (std::max)(0, total - 1);
                changed = true;
                break;
            case VK_TAB:
                ctx.show_hidden = !ctx.show_hidden;
                ctx.cursor = 0;
                ctx.scroll = 0;
                ctx.filter.clear();
                changed = true;
                break;
            case VK_RETURN:
                if (total > 0 && ctx.cursor >= 0 && ctx.cursor < total) {
                    auto& src = ctx_list(ctx);
                    result = src[idx[ctx.cursor]].hwnd;
                    running = false;
                }
                break;
            case VK_ESCAPE:
                // First Esc clears filter, second Esc exits picker
                if (!ctx.filter.empty()) {
                    ctx.filter.clear();
                    ctx.cursor = 0;
                    ctx.scroll = 0;
                    changed = true;
                } else {
                    running = false;
                }
                break;
            case VK_BACK:
                if (!ctx.filter.empty()) {
                    ctx.filter.pop_back();
                    ctx.cursor = 0;
                    ctx.scroll = 0;
                    changed = true;
                }
                break;
            default:
                // Type-to-filter: any printable character narrows the list
                if (ch >= L' ' && ch < 0x10000 && !is_ctrl) {
                    ctx.filter += ch;
                    ctx.cursor = 0;
                    ctx.scroll = 0;
                    changed = true;
                }
                break;
        }

        if (running && changed)
            render_picker(hOut, ctx);
    }

    // Restore everything. Show cursor, exit alternate buffer, reset modes.
    write_w(hOut, L"\x1b[?25h\x1b[?1049l");
    SetConsoleMode(hIn,  inMode);
    SetConsoleMode(hOut, outMode);
    SetConsoleOutputCP(saved_out_cp);

    return result;
}

HWND find_by_title(std::wstring_view partial, bool include_minimized)
{
    auto windows = list(include_minimized);

    std::wstring needle(partial);
    std::transform(needle.begin(), needle.end(), needle.begin(), ::towlower);

    // First pass: only check visible windows (prefer those)
    for (auto& w : windows) {
        if (!w.visible)
            continue;
        std::wstring lower_title = w.title;
        std::transform(lower_title.begin(), lower_title.end(),
                       lower_title.begin(), ::towlower);
        if (lower_title.find(needle) != std::wstring::npos)
            return w.hwnd;
    }

    // Second pass: check everything including hidden/minimized
    for (auto& w : windows) {
        std::wstring lower_title = w.title;
        std::transform(lower_title.begin(), lower_title.end(),
                       lower_title.begin(), ::towlower);
        if (lower_title.find(needle) != std::wstring::npos)
            return w.hwnd;
    }

    return nullptr;
}

bool is_capture_protected(HWND hwnd)
{
    // SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE) = "don't screenshot me"
    // Some banking apps use this. WGC respects it and returns a black frame.
    // We warn the user but don't refuse - maybe they're testing their own app.
    DWORD affinity = 0;
    if (!GetWindowDisplayAffinity(hwnd, &affinity))
        return false;
    return (affinity == WDA_EXCLUDEFROMCAPTURE) || (affinity == WDA_MONITOR);
}

bool is_minimized(HWND hwnd)
{
    return IsIconic(hwnd) != 0;
}

bool get_window_screen_rect(HWND hwnd, RECT* out)
{
    if (!out)
        return false;

    // DWMWA_EXTENDED_FRAME_BOUNDS gives us the actual visible bounds,
    // NOT the inflated rect with Win11's invisible 6px drop-shadow border.
    // GetWindowRect includes the shadow. At 125% DPI this was off by 6-8px
    // which made the overlay editor look drunk. DWM tells the truth.
    BOOL cmp = FALSE;
    if (SUCCEEDED(DwmIsCompositionEnabled(&cmp)) && cmp) {
        if (SUCCEEDED(DwmGetWindowAttribute(
                hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, out, sizeof(*out))))
            return true;
    }

    return GetWindowRect(hwnd, out) != 0;
}

// AttachThreadInput trick: the canonical way to bypass Windows' foreground
// stealing prevention (SPI_FOREGROUNDLOCKTIMEOUT). We attach our thread's
// input queue to the current foreground thread's, which temporarily gives
// us the right to call SetForegroundWindow successfully.
//
// This is only used by the visual profile editor (--build-profile) to bring
// the overlay window to the front. It's NEVER called during capture.
// The capture path is fully silent - no focus changes whatsoever.
//
// Without this, the overlay would float behind whatever app was active
// and the user couldn't draw regions or press Enter/Esc. We spent a whole
// afternoon debugging "why won't my overlay get keyboard focus" before
// discovering this. SetForegroundWindow just silently fails if you don't
// have foreground rights. Thanks for the helpful error message, Microsoft.
bool force_to_foreground(HWND hwnd)
{
    if (!hwnd || !IsWindow(hwnd))
        return false;

    if (IsIconic(hwnd))
        ShowWindow(hwnd, SW_RESTORE);

    HWND  fg      = GetForegroundWindow();
    DWORD fg_tid  = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
    DWORD our_tid = GetCurrentThreadId();
    DWORD tgt_tid = GetWindowThreadProcessId(hwnd, nullptr);

    bool attached_fg  = false;
    bool attached_tgt = false;

    // Attach to both the foreground thread and the target thread
    if (fg_tid && fg_tid != our_tid)
        attached_fg = AttachThreadInput(our_tid, fg_tid, TRUE) != 0;
    if (tgt_tid && tgt_tid != our_tid && tgt_tid != fg_tid)
        attached_tgt = AttachThreadInput(our_tid, tgt_tid, TRUE) != 0;

    // Now we're attached - all four of these should work
    BringWindowToTop(hwnd);
    SetForegroundWindow(hwnd);
    SetActiveWindow(hwnd);
    SetFocus(hwnd);
    SetWindowPos(hwnd, HWND_TOP, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);

    // Clean up - detach thread inputs
    if (attached_tgt) AttachThreadInput(our_tid, tgt_tid, FALSE);
    if (attached_fg)  AttachThreadInput(our_tid, fg_tid,  FALSE);

    return GetForegroundWindow() == hwnd;
}

// Pre-flight validation: will WGC even accept this HWND?
// Better to fail here with a clear message than get a cryptic 0x80070057
// three function calls later.
bool is_capturable_target(HWND hwnd, std::wstring* reason)
{
    auto fail = [&](const wchar_t* msg) {
        if (reason) *reason = msg;
        return false;
    };

    if (!hwnd || !IsWindow(hwnd))
        return fail(L"invalid window handle");

    if (is_cloaked(hwnd))
        return fail(L"window is cloaked (likely a suspended UWP app)");

    // HWND_MESSAGE parent = message-only window = no visual surface at all
    HWND msg_only = reinterpret_cast<HWND>(static_cast<INT_PTR>(-3));
    if (GetAncestor(hwnd, GA_PARENT) == msg_only)
        return fail(L"message-only window has no surface to capture");

    HWND root = GetAncestor(hwnd, GA_ROOT);
    if (root && root != hwnd)
        return fail(L"not a top-level window (child of another window)");

    wchar_t cls[256]{};
    GetClassNameW(hwnd, cls, _countof(cls));
    std::wstring cls_low = to_lower(cls);
    if (cls_low.find(L"gdi+") != std::wstring::npos)
        return fail(L"GDI+ utility window has no renderable surface");
    if (cls_low.find(L"broadcastlistener") != std::wstring::npos)
        return fail(L"broadcast listener window has no renderable surface");

    return true;
}

// =====================================================================
// Stealth capture: the tricky part
//
// Problem: WGC can only capture windows that are "visible" in the DWM
// sense - they need a composited surface. Minimized and SW_HIDE windows
// don't have one.
//
// Solution: temporarily un-minimize/un-hide the window to a position
// way off-screen (-8000, -8000) where no physical monitor exists.
// WGC happily captures it, then we put it back.
//
// What we tried and why it didn't work:
//
// 1. DWMWA_CLOAK (DWM cloaking): cleanest approach in theory. The window
//    stays invisible but DWM still composites it. Except WGC ALSO can't
//    capture cloaked windows. It throws E_INVALIDARG. Brilliant.
//
// 2. ITaskbarList::DeleteTab: hide the taskbar button during capture so
//    the user doesn't see it flash. Works great... until WGC rejects
//    the window because removing the Shell tab invalidates some internal
//    ID that WGC needs. You literally cannot have both.
//
// 3. Current approach: off-screen placement + DWMWA_TRANSITIONS_FORCEDISABLED.
//    The window IS technically restored and visible, but at (-8000,-8000)
//    which is outside any monitor. The transition disable kills Win11's
//    minimize/restore animation so nothing visually "flies" anywhere.
//    Only remaining artifact: taskbar icon briefly flickers.
//    Not perfect, but it's the best WGC allows.
// =====================================================================

static void disable_transitions(HWND hwnd, bool disable)
{
    BOOL value = disable ? TRUE : FALSE;
    DwmSetWindowAttribute(hwnd, DWMWA_TRANSITIONS_FORCEDISABLED,
        &value, sizeof(value));
}

StealthState stealth_show(HWND hwnd)
{
    StealthState ss;
    ss.hwnd          = hwnd;
    ss.was_minimized = IsIconic(hwnd) != 0;
    ss.was_hidden    = !ss.was_minimized && (IsWindowVisible(hwnd) == 0);

    if (!ss.was_minimized && !ss.was_hidden)
        return ss;  // already visible, nothing to do

    // Kill the animation BEFORE changing window state
    disable_transitions(hwnd, true);
    ss.transitions_disabled = true;

    if (ss.was_minimized) {
        // Save current placement so we can restore it exactly
        ss.placement.length = sizeof(WINDOWPLACEMENT);
        GetWindowPlacement(hwnd, &ss.placement);

        // SW_SHOWNOACTIVATE = restore but don't steal focus from whatever
        // the user is currently doing. The off-screen rect (-8000,-8000)
        // means it restores to the shadow realm instead of the desktop.
        WINDOWPLACEMENT wp = ss.placement;
        wp.showCmd          = SW_SHOWNOACTIVATE;
        wp.rcNormalPosition = { -8000, -8000, -6000, -6000 };
        SetWindowPlacement(hwnd, &wp);
    } else {
        // Window was SW_HIDE'd. Save original rect so we can put it back.
        ss.have_orig_rect = GetWindowRect(hwnd, &ss.orig_rect) != 0;

        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        SetWindowPos(hwnd, HWND_BOTTOM, -8000, -8000, 0, 0,
            SWP_NOSIZE | SWP_NOACTIVATE);

        // Some hidden windows report 0x0 size. If so, give them something
        // reasonable so WGC has pixels to work with.
        if (ss.have_orig_rect) {
            const long w = ss.orig_rect.right  - ss.orig_rect.left;
            const long h = ss.orig_rect.bottom - ss.orig_rect.top;
            if (w <= 1 || h <= 1) {
                SetWindowPos(hwnd, HWND_BOTTOM, -8000, -8000, 800, 600,
                    SWP_NOACTIVATE);
            }
        }

        // Force DWM to actually render this window. Without this,
        // TryGetNextFrame might spin for the full 3 seconds.
        RedrawWindow(hwnd, nullptr, nullptr,
            RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN | RDW_FRAME);
    }

    // Give DWM time to composite the newly "visible" window.
    // 350ms is enough for most apps. Notepad sometimes needs 2 seconds
    // but capture.cpp retries for up to 3 seconds anyway.
    Sleep(350);

    ss.active = true;
    return ss;
}

void stealth_hide(HWND hwnd, const StealthState& state)
{
    if (!state.active) {
        // Even if we didn't actually change window state, we might have
        // disabled transitions. Clean that up.
        if (state.transitions_disabled)
            disable_transitions(hwnd, false);
        return;
    }

    // Put it back exactly how we found it
    if (state.was_minimized) {
        SetWindowPlacement(hwnd, &state.placement);
    } else if (state.was_hidden) {
        ShowWindow(hwnd, SW_HIDE);
        if (state.have_orig_rect) {
            SetWindowPos(hwnd, nullptr,
                state.orig_rect.left, state.orig_rect.top, 0, 0,
                SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }

    // Re-enable animations for this window
    if (state.transitions_disabled)
        disable_transitions(hwnd, false);
}

} // namespace sl::window
