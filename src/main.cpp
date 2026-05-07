// main.cpp - Where it all comes together.
//
// "I think I can take a fancy screenshot of an application, like Slack,
//  Microsoft Teams, or Discord, using WinRT then use WinRT to OCR it
//  into readable and parseable text from C/C++.
//  It is basically a really convoluted way to do keylogging or espionage."
//                                          - Vx-underground
//
// Well... here it is. WinRT capture + WinRT OCR + stealth + profiles.
// All from a single .exe. No external dependencies beyond what ships
// with Windows 11. Pure C++ and WinRT, nothing else.

#include "window.hpp"
#include "capture.hpp"
#include "ocr.hpp"
#include "util.hpp"
#include "profile.hpp"
#include "overlay.hpp"

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Media.Ocr.h>
#include <winrt/Windows.Globalization.h>
#include <winrt/Windows.Foundation.Collections.h>

#include <iostream>
#include <fstream>
#include <string>
#include <thread>
#include <chrono>
#include <optional>
#include <io.h>
#include <fcntl.h>

// DPI awareness setup. Without this, at 125% scaling the overlay was
// offset by ~6px from the target window because Windows helpfully
// "scaled" our pixel coordinates. Had to dynamic-load the functions
// because the app also runs on older Win10 where PerMonitorV2 doesn't exist.
static void enable_per_monitor_dpi()
{
    // Try the best option first: PerMonitorV2 (Win10 1607+)
    if (HMODULE u32 = GetModuleHandleW(L"user32.dll")) {
        using SetCtxFn = BOOL(WINAPI*)(HANDLE);
        auto fn = reinterpret_cast<SetCtxFn>(
            GetProcAddress(u32, "SetProcessDpiAwarenessContext"));
        // -4 = DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
        if (fn && fn(reinterpret_cast<HANDLE>(static_cast<INT_PTR>(-4))))
            return;
    }
    // Fallback: PerMonitor V1 (Win 8.1+)
    if (HMODULE shcore = LoadLibraryW(L"shcore.dll")) {
        using SetAwFn = HRESULT(WINAPI*)(int);
        auto fn = reinterpret_cast<SetAwFn>(
            GetProcAddress(shcore, "SetProcessDpiAwareness"));
        // 2 = PROCESS_PER_MONITOR_DPI_AWARE
        if (fn && SUCCEEDED(fn(2)))
            return;
    }
    // Last resort: system DPI aware (Vista+)
    SetProcessDPIAware();
}

static void print_banner()
{
    std::wcout
        << L"\n"
        << L"        .--((  ((---.       \n"
        << L"      .'    .-==-.    '.     \n"
        << L"     /    .'  ()  '.    \\    SilentLens\n"
        << L"     \\    '.      .'    /    WinRT screen-capture + OCR\n"
        << L"      '.    '-==-'    .'     Coded by Mohammed Abuhassan\n"
        << L"        '---))  ))--'       \n"
        << L"\n";
}

static void print_usage()
{
    print_banner();
    std::wcout
        << L"Usage:  silentlens.exe [options]\n\n"
        << L"Target:\n"
        << L"  --title   <substring>  Capture window whose title contains <substring>\n"
        << L"  --hwnd    <hex>        Capture window by HWND (e.g. 0x1A2B3C)\n\n"
        << L"Output:\n"
        << L"  --output  <path>       Save OCR text to file (UTF-8)\n"
        << L"  --raw                  Raw output (no chrome/content separation)\n"
        << L"  --chrome               Include chrome (title bar, menus) in output\n"
        << L"  --lang    <tag>        OCR language (e.g. en-US, ar-SA, zh-CN, ru-RU)\n"
        << L"  --list-langs           Show available OCR languages and exit\n\n"
        << L"Profiles:\n"
        << L"  --profile <path.json>  Load a region profile for structured extraction\n"
        << L"  --scan                 Show all OCR lines with coordinates\n"
        << L"  --save-profile <path>  Save auto-detected layout as a profile JSON\n"
        << L"  --build-profile <path> Visual region editor (dim overlay + save JSON)\n\n"
        << L"Advanced:\n"
        << L"  --stealth              [default] Capture hidden/minimized windows by\n"
        << L"                          briefly placing them off-screen without focus\n"
        << L"  --no-stealth           Refuse to touch hidden or minimized windows\n"
        << L"  --loop    <seconds>    Repeat capture every N seconds\n"
        << L"  --help                 Show this message\n\n"
        << L"If no --title or --hwnd is given, an interactive window list is shown.\n\n";
}

struct Args {
    std::wstring title;
    HWND         hwnd = nullptr;
    std::wstring lang;
    std::wstring output;
    std::wstring profile_path;
    std::wstring save_profile_path;
    std::wstring build_profile_path;
    int          loop_sec = 0;
    bool         help = false;
    bool         raw = false;
    bool         chrome = false;
    bool         scan = false;
    bool         list_langs = false;
    bool         stealth = true;   // on by default - the whole point is being silent
};

// Validate that a flag's value is present and doesn't look like another flag.
// This exists because the old parser silently ate `--build-profile --title Foo`
// (consuming "--title" as the path) and the user got a normal capture instead
// of the visual editor. That was fun to debug.
static bool need_value(const wchar_t* flag, int& i, int argc, wchar_t* argv[],
                       std::wstring& out)
{
    if (i + 1 >= argc) {
        std::wcerr << L"[SilentLens] Error: " << flag << L" requires a value.\n";
        return false;
    }
    std::wstring v = argv[i + 1];
    // If it starts with '-' but isn't a negative number, it's probably another flag
    if (!v.empty() && v[0] == L'-' && !(v.size() > 1 && (iswdigit(v[1]) || v[1] == L'.'))) {
        std::wcerr << L"[SilentLens] Error: " << flag << L" requires a value (got '"
                   << v << L"' which looks like another flag).\n";
        return false;
    }
    out = v;
    ++i;
    return true;
}

// Argument parser with actual error reporting. The previous version silently
// dropped unknown flags and swallowed missing values. Typos like "--build-profle"
// went undetected. Now everything is explicit: missing value = error, unknown
// flag = error, and we tell you exactly what went wrong.
static Args parse_args(int argc, wchar_t* argv[], bool* ok)
{
    Args args{};
    *ok = true;

    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];

        if (a == L"--help" || a == L"-h") { args.help = true; }
        else if (a == L"--title") {
            if (!need_value(L"--title", i, argc, argv, args.title)) { *ok = false; return args; }
        }
        else if (a == L"--hwnd") {
            std::wstring v;
            if (!need_value(L"--hwnd", i, argc, argv, v)) { *ok = false; return args; }
            try {
                args.hwnd = reinterpret_cast<HWND>(
                    static_cast<uintptr_t>(std::stoull(v, nullptr, 16)));
            } catch (const std::exception&) {
                std::wcerr << L"[SilentLens] Error: --hwnd expects a hex value (got '" << v << L"').\n";
                *ok = false; return args;
            }
        }
        else if (a == L"--lang") {
            if (!need_value(L"--lang", i, argc, argv, args.lang)) { *ok = false; return args; }
        }
        else if (a == L"--output") {
            if (!need_value(L"--output", i, argc, argv, args.output)) { *ok = false; return args; }
        }
        else if (a == L"--raw")    { args.raw = true; }
        else if (a == L"--chrome") { args.chrome = true; }
        else if (a == L"--profile") {
            if (!need_value(L"--profile", i, argc, argv, args.profile_path)) { *ok = false; return args; }
        }
        else if (a == L"--scan")   { args.scan = true; }
        else if (a == L"--save-profile") {
            if (!need_value(L"--save-profile", i, argc, argv, args.save_profile_path)) { *ok = false; return args; }
        }
        else if (a == L"--build-profile") {
            if (!need_value(L"--build-profile", i, argc, argv, args.build_profile_path)) { *ok = false; return args; }
        }
        else if (a == L"--list-langs") { args.list_langs = true; }
        else if (a == L"--stealth")    { args.stealth = true; }
        else if (a == L"--no-stealth") { args.stealth = false; }
        else if (a == L"--loop") {
            std::wstring v;
            if (!need_value(L"--loop", i, argc, argv, v)) { *ok = false; return args; }
            try {
                args.loop_sec = std::stoi(v);
            } catch (const std::exception&) {
                std::wcerr << L"[SilentLens] Error: --loop expects an integer (got '" << v << L"').\n";
                *ok = false; return args;
            }
        }
        else {
            std::wcerr << L"[SilentLens] Error: unknown argument '" << a << L"'.\n";
            *ok = false; return args;
        }
    }
    return args;
}

static void do_list_langs()
{
    namespace wmo = winrt::Windows::Media::Ocr;
    auto langs = wmo::OcrEngine::AvailableRecognizerLanguages();

    std::wcout << L"\n  Available OCR languages (" << langs.Size() << L"):\n\n";
    for (uint32_t i = 0; i < langs.Size(); ++i) {
        auto lang = langs.GetAt(i);
        std::wcout << L"  " << lang.LanguageTag().c_str()
                   << L"  (" << lang.DisplayName().c_str() << L")\n";
    }
    std::wcout << L"\n  Usage: silentlens.exe --title \"app\" --lang ar-SA\n"
               << L"  Install more: Settings > Time & Language > Language\n\n";
    std::wcout.flush();
}

// Figure out which window to capture. Priority: --hwnd > --title > interactive picker
static HWND resolve_target(const Args& args)
{
    if (args.hwnd)
        return args.hwnd;

    if (!args.title.empty()) {
        HWND found = sl::window::find_by_title(args.title, args.stealth);
        if (!found) {
            std::wcerr << L"[SilentLens] No window matching \"" << args.title << L"\"\n";
            return nullptr;
        }
        return found;
    }

    return sl::window::pick(args.stealth);
}

static void write_to_console(const std::wstring& text)
{
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    if (hOut == INVALID_HANDLE_VALUE) return;

    std::wstring output = L"\n--- OCR Output ---\n" + text + L"\n--- End ---\n";
    DWORD written = 0;
    WriteConsoleW(hOut, output.c_str(), static_cast<DWORD>(output.size()), &written, nullptr);
}

static void write_to_file(const std::wstring& path, const std::wstring& text, bool append)
{
    std::ofstream ofs(path, append ? std::ios::app : std::ios::trunc);
    if (!ofs) {
        std::wcerr << L"[SilentLens] Failed to open output file: " << path << L"\n";
        return;
    }

    int needed = WideCharToMultiByte(CP_UTF8, 0, text.c_str(),
        static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::string utf8(needed, '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(),
        static_cast<int>(text.size()), utf8.data(), needed, nullptr, nullptr);

    ofs << utf8 << "\n";
    ofs.close();
}

// Estimate the chrome height (title bar + menu bar) by comparing the
// window rect with the client area origin. Uses the DPI ratio between
// logical and physical sizes to handle scaled displays correctly.
static float compute_chrome_px(HWND hwnd, int32_t bitmap_height)
{
    RECT wr{};
    if (GetWindowRect(hwnd, &wr)) {
        POINT origin{ 0, 0 };
        ClientToScreen(hwnd, &origin);
        int logical_chrome = origin.y - wr.top;
        int logical_height = wr.bottom - wr.top;
        if (logical_height > 0) {
            float dpi_scale = static_cast<float>(bitmap_height)
                            / static_cast<float>(logical_height);
            return logical_chrome * dpi_scale;
        }
    }
    return -1.0f;
}

// Visual profile editor: opens the dim overlay on top of the target window.
// Uses force_to_foreground to bring the target forward so you can see what
// you're drawing on. This is the ONLY place we touch foreground during the
// entire app lifecycle. The normal capture path never steals focus.
static void do_build_profile(HWND hwnd, const Args& args)
{
    if (!IsWindow(hwnd))
        return;

    wchar_t title[256]{};
    GetWindowTextW(hwnd, title, _countof(title));

    std::wcerr << L"[SilentLens] Opening visual region editor on: " << title << L"\n";
    std::wcerr << L"             Drag rectangles -> name them -> Enter to save -> Esc to cancel.\n";

    if (!sl::window::force_to_foreground(hwnd))
        std::wcerr << L"[SilentLens] Note: target may not be on top; overlay still aligns to its rect.\n";

    std::this_thread::sleep_for(std::chrono::milliseconds(220));

    if (!sl::overlay::run_editor(hwnd, args.build_profile_path))
        std::wcerr << L"[SilentLens] Profile editor closed without saving.\n";
    else
        std::wcerr << L"[SilentLens] Profile saved to: "
                   << args.build_profile_path << L"\n";
}

// The main capture + OCR pipeline. This is where the silly idea happens:
// 1. Validate the target (is it even capturable?)
// 2. Stealth-show if minimized/hidden (off-screen, no focus change)
// 3. WGC capture (GPU-rendered screenshot)
// 4. WinRT OCR (on-device text recognition)
// 5. Output formatting (chrome/content separation, profiles)
// 6. Stealth-hide (put the window back how we found it)
//
// The targeted user doesn't see any of this. Their current app stays in front.
// The target window briefly exists at (-8000,-8000) and then goes back.
// Only the taskbar icon flickers for ~350ms. Best we can do with WGC.
static void run_once(HWND hwnd, const sl::util::D3DContext& d3d,
                     const Args& args, const sl::profile::Profile* prof,
                     bool append)
{
    // Pre-flight check: will WGC even accept this HWND?
    {
        std::wstring reason;
        if (!sl::window::is_capturable_target(hwnd, &reason)) {
            std::wcerr << L"[SilentLens] Cannot capture this window: "
                       << reason << L"\n";
            return;
        }
    }

    if (sl::window::is_capture_protected(hwnd)) {
        std::wcerr << L"[SilentLens] Warning: window has SetWindowDisplayAffinity "
                      L"protection. Capture may return a black frame.\n";
    }

    wchar_t title[256]{};
    GetWindowTextW(hwnd, title, _countof(title));
    std::wcerr << L"[SilentLens] Capturing: " << title << L"\n";

    const bool minimized = sl::window::is_minimized(hwnd);
    const bool hidden    = !minimized && IsWindowVisible(hwnd) == 0;

    if ((minimized || hidden) && !args.stealth) {
        std::wcerr << L"[SilentLens] Target is "
                   << (minimized ? L"minimized" : L"hidden")
                   << L" and --no-stealth is set. Refusing.\n";
        return;
    }

    // Stealth show: un-minimize or un-hide to off-screen position.
    // This is the magic that makes WGC work on invisible windows.
    sl::window::StealthState ss;
    if (minimized || hidden) {
        std::wcerr << L"[SilentLens] Target is "
                   << (minimized ? L"minimized" : L"hidden")
                   << L". Stealth-capturing off-screen without focus...\n";
        ss = sl::window::stealth_show(hwnd);
    }

    // Capture! If this throws, we still restore the window state.
    winrt::Windows::Graphics::Imaging::SoftwareBitmap bitmap{ nullptr };
    try {
        bitmap = sl::capture::grab(hwnd, d3d);
    } catch (...) {
        sl::window::stealth_hide(hwnd, ss);
        throw;
    }
    sl::window::stealth_hide(hwnd, ss);

    if (ss.active) {
        std::wcerr << L"[SilentLens] Window state restored ("
                   << (ss.was_minimized ? L"re-minimized" : L"re-hidden")
                   << L").\n";
    }

    std::wcerr << L"[SilentLens] Frame captured ("
               << bitmap.PixelWidth() << L"x" << bitmap.PixelHeight() << L")\n";

    float chrome_px = compute_chrome_px(hwnd, bitmap.PixelHeight());

    // OCR the captured frame. This is the second half of the silly idea.
    std::wcerr << L"[SilentLens] Running OCR...\n";
    auto result = sl::ocr::recognize(bitmap, args.lang, chrome_px, prof);

    size_t total = result.chrome_lines.size() + result.content_lines.size();
    if (total == 0) {
        std::wcerr << L"[SilentLens] No text detected in frame.\n";
        return;
    }

    bool using_profile = prof && !prof->regions.empty();

    std::wcerr << L"[SilentLens] OCR: " << result.chrome_lines.size()
               << L" chrome lines, " << result.content_lines.size()
               << L" content lines.";
    if (using_profile)
        std::wcerr << L" (profile: " << prof->name << L")";
    std::wcerr << L"\n";

    // Format output based on flags
    std::wstring output;
    if (args.scan) {
        output = sl::ocr::format_scan(result, {});
    } else if (args.raw) {
        for (auto& l : result.chrome_lines)
            output += l.text + L"\n";
        for (auto& l : result.content_lines)
            output += l.text + L"\n";
    } else {
        output = sl::ocr::format_result(result, args.chrome, using_profile);
    }

    write_to_console(output);

    if (!args.output.empty()) {
        write_to_file(args.output, output, append);
        std::wcerr << L"[SilentLens] Saved to: " << args.output << L"\n";
    }

    // Auto-save profile if requested
    if (!args.save_profile_path.empty()) {
        sl::profile::Profile auto_prof;
        auto_prof.name = title;
        auto_prof.match_title = title;

        float ih = static_cast<float>(result.image_height);
        float cutoff = result.chrome_cutoff_y / ih;

        sl::profile::Region chrome_r;
        chrome_r.name = L"titlebar_menu";
        chrome_r.type = sl::profile::RegionType::chrome;
        chrome_r.x = 0; chrome_r.y = 0;
        chrome_r.w = 1.0f; chrome_r.h = cutoff;
        auto_prof.regions.push_back(chrome_r);

        sl::profile::Region content_r;
        content_r.name = L"content";
        content_r.type = sl::profile::RegionType::content;
        content_r.x = 0; content_r.y = cutoff;
        content_r.w = 1.0f; content_r.h = 1.0f - cutoff;
        auto_prof.regions.push_back(content_r);

        if (sl::profile::save(args.save_profile_path, auto_prof))
            std::wcerr << L"[SilentLens] Profile saved to: "
                       << args.save_profile_path << L"\n";
        else
            std::wcerr << L"[SilentLens] Failed to save profile.\n";
    }
}

int wmain(int argc, wchar_t* argv[])
{
    // DPI awareness MUST be set before creating any windows or calling
    // any Win32 function that touches coordinates. Otherwise everything
    // is off at non-100% scaling. Found this out the hard way at 125%.
    enable_per_monitor_dpi();

    try {
        // Multi-threaded apartment because WGC's frame callbacks need it.
        // STA would deadlock on TryGetNextFrame.
        winrt::init_apartment(winrt::apartment_type::multi_threaded);

        bool parse_ok = false;
        auto args = parse_args(argc, argv, &parse_ok);

        if (!parse_ok) {
            std::wcerr << L"\n  Run silentlens.exe --help for usage.\n";
            return 2;
        }

        if (args.help) {
            print_usage();
            return 0;
        }

        if (args.list_langs) {
            print_banner();
            do_list_langs();
            return 0;
        }

        print_banner();

        HWND hwnd = resolve_target(args);
        if (!hwnd) return 1;

        // --build-profile is a separate flow: visual editor, not capture
        if (!args.build_profile_path.empty()) {
            do_build_profile(hwnd, args);
            return 0;
        }

        auto d3d = sl::util::create_d3d11_device();

        std::optional<sl::profile::Profile> loaded_profile;
        const sl::profile::Profile* prof_ptr = nullptr;

        if (!args.profile_path.empty()) {
            loaded_profile = sl::profile::load(args.profile_path);
            if (loaded_profile) {
                prof_ptr = &*loaded_profile;
                std::wcerr << L"[SilentLens] Loaded profile: "
                           << loaded_profile->name << L" ("
                           << loaded_profile->regions.size()
                           << L" regions)\n";
            } else {
                std::wcerr << L"[SilentLens] Warning: could not load profile: "
                           << args.profile_path << L"\n";
            }
        }

        if (args.loop_sec > 0) {
            // Continuous capture mode. Great for monitoring a chat window.
            // Ctrl+C to stop. The "espionage" part of the silly idea.
            std::wcerr << L"[SilentLens] Loop mode: every "
                       << args.loop_sec << L"s. Ctrl+C to stop.\n\n";
            bool first = true;
            for (;;) {
                if (!IsWindow(hwnd)) {
                    std::wcerr << L"[SilentLens] Target window closed.\n";
                    return 1;
                }
                run_once(hwnd, d3d, args, prof_ptr, !first);
                first = false;
                std::this_thread::sleep_for(std::chrono::seconds(args.loop_sec));
            }
        } else {
            run_once(hwnd, d3d, args, prof_ptr, false);
        }

        return 0;
    }
    catch (const winrt::hresult_error& e) {
        std::wcerr << L"[SilentLens] WinRT error: " << e.message().c_str()
                   << L" (0x" << std::hex << static_cast<uint32_t>(e.code()) << L")\n";
        std::wcerr.flush();
        return 1;
    }
    catch (const std::exception& e) {
        std::cerr << "[SilentLens] Error: " << e.what() << "\n";
        std::cerr.flush();
        return 1;
    }
    catch (...) {
        std::wcerr << L"[SilentLens] Unknown exception.\n";
        std::wcerr.flush();
        return 1;
    }
}
