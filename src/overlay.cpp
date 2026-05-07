// overlay.cpp - The visual region editor. Also known as "the file we
// rewrote twice because transparency is harder than it looks."
//
// First attempt: UpdateLayeredWindow with per-pixel alpha PARGB bitmap.
// Result: 250 lines of code, black rectangles, nothing rendered.
// Second attempt: SetLayeredWindowAttributes with uniform alpha + standard WM_PAINT.
// Result: it works. Should've done this from the start.
//
// The alpha was 215 (84% opaque) originally which made the target window
// almost invisible. User couldn't see what they were outlining. Dropped
// to 170 (~67%) and now it's a nice dim overlay where you can still read
// the content underneath.
//
// Also: GDI+ headers are cursed. <objidl.h> MUST come before <gdiplus.h>
// or you get 400 lines of IUnknown errors. Why? Don't ask.

#include "overlay.hpp"
#include "window.hpp"
#include "profile.hpp"

#include <Windows.h>
#include <objidl.h>     // must be before gdiplus.h. seriously.
#include <gdiplus.h>
#include <windowsx.h>

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#pragma comment(lib, "gdiplus.lib")

namespace sl::overlay {

namespace {

using sl::profile::RegionType;

struct DrawnRegion {
    RECT         rc{};
    std::wstring name;
    RegionType   type = RegionType::content;
};

constexpr UINT k_timer_sync   = 1;      // timer ID for tracking target window
constexpr int  k_status_h     = 38;     // pixels reserved for bottom status bar
constexpr BYTE k_layer_alpha  = 170;    // ~67% opacity. was 215 but too dark
constexpr int  k_handle_half  = 6;      // half-size of resize handle squares

// Interaction state machine. Started with just "dragging" bool + POINT.
// Then we added move and resize and needed a proper state machine.
// Classic "I'll just add one more feature" escalation.
enum class Mode { idle, creating, moving, resizing };

// Which resize handle is being dragged? 8 edges + body (for move)
enum class Handle {
    none = 0,
    nw, n, ne,
    w,     e,
    sw, s, se,
    body
};

struct EditorState {
    HWND                     hwnd   = nullptr;
    HWND                     target = nullptr;
    std::wstring             save_path;

    std::vector<DrawnRegion> regions;
    int                      sel = -1;    // selected region index, -1 = none

    Mode                     mode           = Mode::idle;
    Handle                   active_handle  = Handle::none;
    RECT                     drag_start_rc{};  // region rect when drag started
    POINT                    drag_anchor{};     // mouse position when drag started
    RECT                     rubber{};          // rubber-band rect for creating

    POINT                    mouse_client{};
    bool                     have_mouse = false;

    int                      auto_name_counter = 0;

    bool                     cancelled = false;
    bool                     saved     = false;
};

// Sometimes RECT has left > right after a drag. This fixes it.
static void normalize_rect(RECT& r)
{
    if (r.left > r.right)
        std::swap(r.left, r.right);
    if (r.top > r.bottom)
        std::swap(r.top, r.bottom);
}

static RECT rect_from_points(POINT a, POINT b)
{
    RECT r{};
    r.left   = (std::min)(a.x, b.x);
    r.top    = (std::min)(a.y, b.y);
    r.right  = (std::max)(a.x, b.x);
    r.bottom = (std::max)(a.y, b.y);
    return r;
}

// Drawable area = client height minus the status bar at the bottom
static int draw_height(HWND hwnd)
{
    RECT cr{};
    GetClientRect(hwnd, &cr);
    const int h = static_cast<int>(cr.bottom - cr.top) - k_status_h;
    return (std::max)(0, h);
}

// Which region is the point inside? Checks top-to-bottom (last drawn = on top)
static int hit_test(const std::vector<DrawnRegion>& regs, POINT p)
{
    for (int i = static_cast<int>(regs.size()) - 1; i >= 0; --i) {
        if (PtInRect(&regs[static_cast<size_t>(i)].rc, p))
            return i;
    }
    return -1;
}

static bool near_point(POINT p, int cx, int cy)
{
    return std::abs(p.x - cx) <= k_handle_half &&
           std::abs(p.y - cy) <= k_handle_half;
}

// Check if mouse is over one of the 8 resize handles of a rect
static Handle hit_handle(const RECT& r, POINT p)
{
    const int mx = (r.left + r.right) / 2;
    const int my = (r.top  + r.bottom) / 2;

    if (near_point(p, r.left,  r.top))    return Handle::nw;
    if (near_point(p, mx,      r.top))    return Handle::n;
    if (near_point(p, r.right, r.top))    return Handle::ne;
    if (near_point(p, r.left,  my))       return Handle::w;
    if (near_point(p, r.right, my))       return Handle::e;
    if (near_point(p, r.left,  r.bottom)) return Handle::sw;
    if (near_point(p, mx,      r.bottom)) return Handle::s;
    if (near_point(p, r.right, r.bottom)) return Handle::se;
    if (PtInRect(&r, p))                  return Handle::body;
    return Handle::none;
}

// Map handle to the correct Win32 cursor (diagonal, horizontal, etc.)
// Using MAKEINTRESOURCEW with magic numbers because IDC_SIZENWSE etc.
// are macros that expand to MAKEINTRESOURCE and the W/A mismatch was
// causing compiler errors. Just hardcode the IDs and move on with life.
static LPCWSTR cursor_for_handle(Handle h)
{
    switch (h) {
        case Handle::nw: case Handle::se: return MAKEINTRESOURCEW(32642);  // SIZENWSE
        case Handle::ne: case Handle::sw: return MAKEINTRESOURCEW(32643);  // SIZENESW
        case Handle::n:  case Handle::s:  return MAKEINTRESOURCEW(32645);  // SIZENS
        case Handle::w:  case Handle::e:  return MAKEINTRESOURCEW(32644);  // SIZEWE
        case Handle::body:                return MAKEINTRESOURCEW(32646);  // SIZEALL (4-way)
        default:                          return MAKEINTRESOURCEW(32515);  // CROSS
    }
}

// Move the edges of a rect based on which handle is being dragged
static void apply_resize(RECT& r, Handle h, POINT cur)
{
    switch (h) {
        case Handle::nw: r.left  = cur.x; r.top    = cur.y; break;
        case Handle::n:                   r.top    = cur.y; break;
        case Handle::ne: r.right = cur.x; r.top    = cur.y; break;
        case Handle::w:  r.left  = cur.x;                   break;
        case Handle::e:  r.right = cur.x;                   break;
        case Handle::sw: r.left  = cur.x; r.bottom = cur.y; break;
        case Handle::s:                   r.bottom = cur.y; break;
        case Handle::se: r.right = cur.x; r.bottom = cur.y; break;
        default: break;
    }
}

// Spawn a new region in the center of the overlay. 1/3 of overlay size.
// Called automatically on WM_CREATE so the editor opens with something
// the user can immediately grab and resize - much better than an empty
// canvas with a "drag to draw" hint that nobody reads.
static void spawn_centered_region(EditorState* st)
{
    RECT cr{};
    GetClientRect(st->hwnd, &cr);
    const int cw = cr.right - cr.left;
    const int ch = draw_height(st->hwnd);
    if (cw < 40 || ch < 40)
        return;

    const int w = (std::max)(60, cw / 3);
    const int h = (std::max)(60, ch / 3);
    const int x = (cw - w) / 2;
    const int y = (ch - h) / 2;

    DrawnRegion dr{};
    dr.rc   = { x, y, x + w, y + h };
    dr.type = RegionType::content;

    ++st->auto_name_counter;
    wchar_t name[32];
    swprintf_s(name, L"region%d", st->auto_name_counter);
    dr.name = name;

    st->regions.push_back(dr);
    st->sel = static_cast<int>(st->regions.size()) - 1;
    InvalidateRect(st->hwnd, nullptr, FALSE);
}

// Keep region within overlay bounds. Without this you can drag a region
// off the edge and it's gone forever (well, until you press Esc and start over).
static void clamp_to_overlay(RECT& r, int cw, int ch)
{
    const int rw = r.right - r.left;
    const int rh = r.bottom - r.top;
    if (r.left < 0)         { r.left  = 0;       r.right  = rw; }
    if (r.top  < 0)         { r.top   = 0;       r.bottom = rh; }
    if (r.right  > cw)      { r.right = cw;      r.left   = cw - rw; }
    if (r.bottom > ch)      { r.bottom = ch;     r.top    = ch - rh; }
    // explicit template args because LONG vs int makes MSVC cry
    r.left   = (std::max<LONG>)(r.left,   0L);
    r.top    = (std::max<LONG>)(r.top,    0L);
    r.right  = (std::min<LONG>)(r.right,  static_cast<LONG>(cw));
    r.bottom = (std::min<LONG>)(r.bottom, static_cast<LONG>(ch));
}

// Convert pixel regions to percentage-based profile. This is the whole
// point of the visual editor - you draw in pixels, we save as percentages
// so the profile works at any window size / resolution.
static void build_profile(HWND target, const std::vector<DrawnRegion>& regs,
                          int cw, int ch, sl::profile::Profile& out)
{
    wchar_t title[512]{};
    GetWindowTextW(target, title, _countof(title));

    out.name        = title;
    out.match_title = title;
    out.regions.clear();

    const float fw = static_cast<float>((std::max)(cw, 1));
    const float fh = static_cast<float>((std::max)(ch, 1));

    for (auto& d : regs) {
        sl::profile::Region r{};
        r.name = d.name;
        r.type = d.type;

        const float x1 = static_cast<float>(d.rc.left)   / fw;
        const float y1 = static_cast<float>(d.rc.top)    / fh;
        const float x2 = static_cast<float>(d.rc.right)  / fw;
        const float y2 = static_cast<float>(d.rc.bottom) / fh;

        r.x = x1;
        r.y = y1;
        r.w = (std::max)(0.0f, x2 - x1);
        r.h = (std::max)(0.0f, y2 - y1);
        out.regions.push_back(r);
    }
}

// Color coding: green = content (text we want), yellow = chrome (UI elements),
// red = ignore (ads, sidebars, etc.)
static Gdiplus::Color type_color(RegionType t, BYTE alpha = 255)
{
    switch (t) {
        case RegionType::chrome:
            return Gdiplus::Color(alpha, 240, 200, 0);   // yellow-ish
        case RegionType::ignore:
            return Gdiplus::Color(alpha, 230, 60, 60);    // red
        default:
            return Gdiplus::Color(alpha, 60, 220, 110);   // green
    }
}

// =====================================================================
// The actual drawing. Everything here runs inside WM_PAINT via
// double-buffered BitBlt. No flickering, no tearing. GDI+ handles
// antialiased text and dashed lines nicely.
// =====================================================================

static void draw_editor(Gdiplus::Graphics& g, EditorState* st)
{
    RECT cr{};
    GetClientRect(st->hwnd, &cr);
    const int cw         = cr.right - cr.left;
    const int draw_bottom = draw_height(st->hwnd);

    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

    // Dark semi-transparent background. The SetLayeredWindowAttributes gives
    // us the overall transparency; this fill adds the dark tint.
    Gdiplus::SolidBrush dim_br(Gdiplus::Color(255, 8, 8, 12));
    g.FillRectangle(&dim_br, 0, 0, cw, draw_bottom);

    // Cyan border around the entire overlay so you can see its bounds
    Gdiplus::Pen border_pen(Gdiplus::Color(255, 0, 200, 255), 3.f);
    g.DrawRectangle(&border_pen, 1, 1, cw - 3, draw_bottom - 3);

    Gdiplus::FontFamily ff(L"Segoe UI");
    Gdiplus::Font       font(&ff, 12.f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::Font       font_sm(&ff, 11.f, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    Gdiplus::SolidBrush text_br(Gdiplus::Color(255, 245, 245, 245));
    Gdiplus::StringFormat str_fmt;

    const float dash[2] = { 6.f, 4.f };

    // Draw each region
    for (size_t i = 0; i < st->regions.size(); ++i) {
        auto& reg = st->regions[i];
        Gdiplus::Rect gr(reg.rc.left, reg.rc.top,
                         reg.rc.right - reg.rc.left,
                         reg.rc.bottom - reg.rc.top);

        // Translucent fill + dashed outline
        Gdiplus::SolidBrush fill_br(type_color(reg.type, 60));
        g.FillRectangle(&fill_br, gr);

        Gdiplus::Pen outline(type_color(reg.type, 255), 2.f);
        outline.SetDashStyle(Gdiplus::DashStyleDash);
        outline.SetDashPattern(dash, 2);
        g.DrawRectangle(&outline, gr);

        // Selected region gets a white highlight + 8 resize handles
        if (static_cast<int>(i) == st->sel) {
            Gdiplus::Pen hi(Gdiplus::Color(255, 255, 255, 255), 2.f);
            g.DrawRectangle(&hi, gr.X - 2, gr.Y - 2, gr.Width + 4, gr.Height + 4);

            // Draw the 8 resize handles as little white squares
            const int hs2 = k_handle_half;
            const int mx  = (reg.rc.left + reg.rc.right)  / 2;
            const int my  = (reg.rc.top  + reg.rc.bottom) / 2;
            const POINT pts[8] = {
                { reg.rc.left,  reg.rc.top    },  // NW
                { mx,           reg.rc.top    },  // N
                { reg.rc.right, reg.rc.top    },  // NE
                { reg.rc.left,  my            },  // W
                { reg.rc.right, my            },  // E
                { reg.rc.left,  reg.rc.bottom },  // SW
                { mx,           reg.rc.bottom },  // S
                { reg.rc.right, reg.rc.bottom },  // SE
            };
            Gdiplus::SolidBrush hbr(Gdiplus::Color(255, 255, 255, 255));
            Gdiplus::Pen        hpn(Gdiplus::Color(255, 0, 0, 0), 1.f);
            for (auto& hp : pts) {
                g.FillRectangle(&hbr, hp.x - hs2, hp.y - hs2, hs2 * 2, hs2 * 2);
                g.DrawRectangle(&hpn, hp.x - hs2, hp.y - hs2, hs2 * 2, hs2 * 2);
            }
        }

        // Label chip above the region showing name + type
        std::wstring caption = L" " + reg.name + L" ["
            + sl::profile::region_type_str(reg.type) + L"] ";
        Gdiplus::SolidBrush caption_bg(type_color(reg.type, 220));
        Gdiplus::RectF measure;
        g.MeasureString(caption.c_str(), -1, &font, Gdiplus::PointF(0, 0), &measure);
        const float lx = static_cast<float>(reg.rc.left);
        const float ly = static_cast<float>(reg.rc.top);
        Gdiplus::RectF label_rc(lx, ly - measure.Height - 2,
                                measure.Width + 8, measure.Height + 4);
        if (label_rc.Y < 0) {
            label_rc.Y = ly + 2;  // flip below if would clip top edge
        }
        g.FillRectangle(&caption_bg, label_rc);
        Gdiplus::SolidBrush black_br(Gdiplus::Color(255, 0, 0, 0));
        g.DrawString(caption.c_str(), -1, &font,
                     Gdiplus::PointF(label_rc.X + 4, label_rc.Y + 2),
                     &str_fmt, &black_br);
    }

    // Rubber band for creating new regions (cyan dashed rect + live % tooltip)
    if (st->mode == Mode::creating) {
        normalize_rect(st->rubber);
        const int rw = st->rubber.right - st->rubber.left;
        const int rh = st->rubber.bottom - st->rubber.top;
        if (rw > 1 && rh > 1) {
            Gdiplus::Pen rub(Gdiplus::Color(255, 0, 220, 255), 2.f);
            rub.SetDashStyle(Gdiplus::DashStyleDash);
            rub.SetDashPattern(dash, 2);
            g.DrawRectangle(&rub, st->rubber.left, st->rubber.top, rw, rh);

            // Live percentage readout so user can see exact coordinates
            const float px = 100.f * static_cast<float>(st->rubber.left)
                              / static_cast<float>((std::max)(cw, 1));
            const float py = 100.f * static_cast<float>(st->rubber.top)
                              / static_cast<float>((std::max)(draw_bottom, 1));
            const float pw = 100.f * static_cast<float>(rw)
                              / static_cast<float>((std::max)(cw, 1));
            const float ph = 100.f * static_cast<float>(rh)
                              / static_cast<float>((std::max)(draw_bottom, 1));

            wchar_t buf[160];
            swprintf_s(buf, L"x=%.1f%%  y=%.1f%%  w=%.1f%%  h=%.1f%%",
                       px, py, pw, ph);

            Gdiplus::SolidBrush coord_bg(Gdiplus::Color(230, 0, 0, 0));
            Gdiplus::RectF cm;
            g.MeasureString(buf, -1, &font, Gdiplus::PointF(0, 0), &cm);
            float cx = static_cast<float>(st->rubber.left + 4);
            float cy = static_cast<float>(st->rubber.bottom + 6);
            if (cy + cm.Height > draw_bottom)
                cy = static_cast<float>(st->rubber.top) - cm.Height - 6.f;
            Gdiplus::RectF coord_rc(cx, cy, cm.Width + 12, cm.Height + 4);
            g.FillRectangle(&coord_bg, coord_rc);
            g.DrawString(buf, -1, &font,
                         Gdiplus::PointF(cx + 6, cy + 2), &str_fmt, &text_br);
        }
    }

    // Mouse crosshair lines + pointer position tooltip (bottom-left)
    if (st->have_mouse) {
        Gdiplus::Pen ch_pen(Gdiplus::Color(160, 0, 255, 255), 1.f);
        ch_pen.SetDashStyle(Gdiplus::DashStyleDot);
        const int mx = st->mouse_client.x;
        const int my = st->mouse_client.y;
        if (my < draw_bottom) {
            g.DrawLine(&ch_pen, 0, my, cw, my);
            g.DrawLine(&ch_pen, mx, 0, mx, draw_bottom);
        }

        const float pmx = 100.f * static_cast<float>(mx)
                           / static_cast<float>((std::max)(cw, 1));
        const float pmy = 100.f * static_cast<float>(my)
                           / static_cast<float>((std::max)(draw_bottom, 1));
        wchar_t tip[96];
        swprintf_s(tip, L" Pointer: %.1f%%, %.1f%% ", pmx, pmy);

        Gdiplus::SolidBrush tip_bg(Gdiplus::Color(220, 0, 0, 0));
        Gdiplus::RectF tm;
        g.MeasureString(tip, -1, &font_sm, Gdiplus::PointF(0, 0), &tm);
        const float tx = 8.f;
        const float ty = static_cast<float>(draw_bottom) - tm.Height - 8.f;
        Gdiplus::RectF tip_rc(tx, ty, tm.Width + 8, tm.Height + 4);
        g.FillRectangle(&tip_bg, tip_rc);
        g.DrawString(tip, -1, &font_sm,
                     Gdiplus::PointF(tx + 4, ty + 2), &str_fmt, &text_br);
    }

    // Status bar at the bottom with keyboard shortcuts
    Gdiplus::SolidBrush bar_bg(Gdiplus::Color(255, 18, 18, 24));
    g.FillRectangle(&bar_bg, 0, draw_bottom, cw, k_status_h);
    Gdiplus::Pen bar_top(Gdiplus::Color(255, 0, 200, 255), 1.f);
    g.DrawLine(&bar_top, 0, draw_bottom, cw, draw_bottom);

    wchar_t status[320];
    swprintf_s(status,
        L"  %zu region%s  |  Drag: move  |  Handles: resize  |  +: new  |  F: fill window  |  R-click: edit  |  Del  |  Enter: save  |  Esc",
        st->regions.size(), st->regions.size() == 1 ? L"" : L"s");
    g.DrawString(status, -1, &font_sm,
                 Gdiplus::PointF(8.f, static_cast<Gdiplus::REAL>(draw_bottom + 11)),
                 &str_fmt, &text_br);
}

// Double-buffered paint: render to offscreen bitmap, then BitBlt to screen.
// Without this the overlay flickers like a strobe light on every mouse move.
static void paint_overlay(EditorState* st, HDC dst_hdc)
{
    RECT cr{};
    GetClientRect(st->hwnd, &cr);
    const int w = cr.right - cr.left;
    const int h = cr.bottom - cr.top;
    if (w <= 0 || h <= 0)
        return;

    HDC     mem    = CreateCompatibleDC(dst_hdc);
    HBITMAP buf    = CreateCompatibleBitmap(dst_hdc, w, h);
    HBITMAP oldbmp = static_cast<HBITMAP>(SelectObject(mem, buf));

    {
        Gdiplus::Graphics g(mem);
        g.Clear(Gdiplus::Color(255, 8, 8, 12));
        draw_editor(g, st);
    }

    BitBlt(dst_hdc, 0, 0, w, h, mem, 0, 0, SRCCOPY);

    SelectObject(mem, oldbmp);
    DeleteObject(buf);
    DeleteDC(mem);
}

// Runs every 100ms: check if the target window moved or resized, and
// reposition our overlay to match. This is how we "stick" to the target.
static void sync_overlay(EditorState* st)
{
    if (!st || !st->target || !IsWindow(st->target)) {
        // Target was closed while we're editing. Bail.
        if (st)
            st->cancelled = true;
        if (st && st->hwnd)
            DestroyWindow(st->hwnd);
        return;
    }

    RECT r{};
    if (!sl::window::get_window_screen_rect(st->target, &r))
        return;

    const int ww = r.right - r.left;
    const int hh = r.bottom - r.top;
    if (ww <= 1 || hh <= 1)
        return;

    RECT cur{};
    GetWindowRect(st->hwnd, &cur);
    if (cur.left != r.left || cur.top != r.top ||
        cur.right != r.right || cur.bottom != r.bottom) {
        SetWindowPos(st->hwnd, HWND_TOPMOST, r.left, r.top, ww, hh,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
        InvalidateRect(st->hwnd, nullptr, FALSE);
    }
}

// =====================================================================
// Region naming dialog - a tiny Win32 popup with name field + radio
// buttons for Content/Chrome/Ignore. Nothing fancy. Gets the job done.
// =====================================================================

struct NameDlgData {
    wchar_t    name[256]{};
    RegionType type = RegionType::content;
    bool       ok   = false;
};

static LRESULT CALLBACK name_box_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
        case WM_NCCREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return TRUE;
        }

        case WM_CREATE: {
            auto* d = reinterpret_cast<NameDlgData*>(
                GetWindowLongPtrW(hwnd, GWLP_USERDATA));

            CreateWindowExW(0, L"STATIC", L"Region name:", WS_CHILD | WS_VISIBLE,
                14, 12, 200, 18, hwnd, nullptr, nullptr, nullptr);

            CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", d->name,
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                14, 32, 380, 24, hwnd,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(1000)),
                nullptr, nullptr);

            CreateWindowExW(0, L"STATIC", L"Type:", WS_CHILD | WS_VISIBLE,
                14, 68, 80, 18, hwnd, nullptr, nullptr, nullptr);

            CreateWindowExW(0, L"BUTTON", L"Content",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTORADIOBUTTON | WS_GROUP,
                14, 88, 110, 22, hwnd,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(2001)),
                nullptr, nullptr);
            CreateWindowExW(0, L"BUTTON", L"Chrome",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTORADIOBUTTON,
                130, 88, 110, 22, hwnd,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(2002)),
                nullptr, nullptr);
            CreateWindowExW(0, L"BUTTON", L"Ignore",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTORADIOBUTTON,
                246, 88, 110, 22, hwnd,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(2003)),
                nullptr, nullptr);

            CreateWindowExW(0, L"BUTTON", L"OK",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                210, 128, 88, 30, hwnd,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDOK)),
                nullptr, nullptr);
            CreateWindowExW(0, L"BUTTON", L"Cancel",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                306, 128, 88, 30, hwnd,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDCANCEL)),
                nullptr, nullptr);

            // Apply system font to all child controls (otherwise they look like Win95)
            EnumChildWindows(hwnd, [](HWND ch, LPARAM lp) -> BOOL {
                (void)lp;
                SendMessageW(ch, WM_SETFONT,
                    reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)),
                    TRUE);
                return TRUE;
            }, 0);

            // Pre-select the current type
            switch (d->type) {
                case RegionType::chrome:
                    SendDlgItemMessageW(hwnd, 2002, BM_SETCHECK, BST_CHECKED, 0);
                    break;
                case RegionType::ignore:
                    SendDlgItemMessageW(hwnd, 2003, BM_SETCHECK, BST_CHECKED, 0);
                    break;
                default:
                    SendDlgItemMessageW(hwnd, 2001, BM_SETCHECK, BST_CHECKED, 0);
                    break;
            }

            HWND edit = GetDlgItem(hwnd, 1000);
            SendMessageW(edit, EM_SETSEL, 0, -1);  // select all text
            SetFocus(edit);
            return 0;
        }

        case WM_COMMAND: {
            auto* d = reinterpret_cast<NameDlgData*>(
                GetWindowLongPtrW(hwnd, GWLP_USERDATA));
            if (!d)
                break;

            const int id   = LOWORD(wParam);
            const int code = HIWORD(wParam);
            if (code == BN_CLICKED) {
                if (id == IDOK) {
                    GetDlgItemTextW(hwnd, 1000, d->name, _countof(d->name));
                    if (SendDlgItemMessageW(hwnd, 2002, BM_GETCHECK, 0, 0) == BST_CHECKED)
                        d->type = RegionType::chrome;
                    else if (SendDlgItemMessageW(hwnd, 2003, BM_GETCHECK, 0, 0) == BST_CHECKED)
                        d->type = RegionType::ignore;
                    else
                        d->type = RegionType::content;
                    d->ok = true;
                    DestroyWindow(hwnd);
                    return 0;
                }
                if (id == IDCANCEL) {
                    d->ok = false;
                    DestroyWindow(hwnd);
                    return 0;
                }
            }
            break;
        }

        case WM_CLOSE: {
            auto* d = reinterpret_cast<NameDlgData*>(
                GetWindowLongPtrW(hwnd, GWLP_USERDATA));
            if (d)
                d->ok = false;
            DestroyWindow(hwnd);
            return 0;
        }

        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static bool register_name_box_class(HINSTANCE inst)
{
    static bool done = false;
    if (done)
        return true;

    WNDCLASSW wc{};
    wc.lpfnWndProc   = name_box_proc;
    wc.hInstance     = inst;
    wc.lpszClassName = L"SilentLensNameBox";
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    wc.hCursor       = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));  // IDC_ARROW

    if (!RegisterClassW(&wc))
        return false;

    done = true;
    return true;
}

// Show the naming dialog centered on the overlay. Modal: disables the
// overlay until the dialog is closed.
static bool show_name_dialog(HWND parent, DrawnRegion& reg, bool is_new, int next_index)
{
    HINSTANCE inst = GetModuleHandleW(nullptr);
    if (!register_name_box_class(inst))
        return false;

    NameDlgData data{};
    if (is_new) {
        swprintf_s(data.name, L"region_%d", next_index);
        data.type = RegionType::content;
    } else {
        wcscpy_s(data.name, reg.name.c_str());
        data.type = reg.type;
    }

    RECT pr{};
    GetWindowRect(parent, &pr);
    const int dlg_w = 420;
    const int dlg_h = 200;
    const int x = pr.left + ((pr.right - pr.left) - dlg_w) / 2;
    const int y = pr.top  + ((pr.bottom - pr.top)  - dlg_h) / 2;

    HWND dlg = CreateWindowExW(
        WS_EX_DLGMODALFRAME | WS_EX_TOPMOST,
        L"SilentLensNameBox",
        L"SilentLens region",
        WS_POPUP | WS_CAPTION | WS_SYSMENU,
        x, y, dlg_w, dlg_h,
        parent, nullptr, inst, &data);

    if (!dlg)
        return false;

    EnableWindow(parent, FALSE);  // disable overlay while dialog is open
    ShowWindow(dlg, SW_SHOW);
    UpdateWindow(dlg);
    SetForegroundWindow(dlg);

    // Run a mini message loop just for this dialog
    MSG msg{};
    while (IsWindow(dlg)) {
        const int gm = GetMessageW(&msg, nullptr, 0, 0);
        if (gm <= 0)
            break;

        if (!IsDialogMessageW(dlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    // Re-enable overlay and give it focus back
    EnableWindow(parent, TRUE);
    SetForegroundWindow(parent);
    SetFocus(parent);

    if (!data.ok)
        return false;

    reg.name = data.name;
    reg.type = data.type;
    if (reg.name.empty())
        reg.name = L"unnamed";
    return true;
}

// =====================================================================
// Main overlay window procedure. This is where all the mouse/keyboard
// interaction happens. The state machine (Mode + Handle) was added
// when we realized "just bool dragging" doesn't cut it for move + resize.
// =====================================================================

static LRESULT CALLBACK overlay_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    auto* st = reinterpret_cast<EditorState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (msg) {
        case WM_NCCREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }

        case WM_CREATE: {
            auto* s = reinterpret_cast<EditorState*>(
                GetWindowLongPtrW(hwnd, GWLP_USERDATA));
            if (s) {
                s->hwnd = hwnd;
                // Auto-spawn a centered region so the user has something
                // to grab immediately. Nobody reads "drag to draw" hints.
                spawn_centered_region(s);
            }
            SetTimer(hwnd, k_timer_sync, 100, nullptr);
            return 0;
        }

        // Dynamic cursor: changes based on what's under the mouse
        case WM_SETCURSOR: {
            if (!st || LOWORD(lParam) != HTCLIENT)
                return DefWindowProcW(hwnd, msg, wParam, lParam);
            POINT p{};
            GetCursorPos(&p);
            ScreenToClient(hwnd, &p);
            Handle h = Handle::none;
            if (st->sel >= 0 && st->sel < static_cast<int>(st->regions.size()))
                h = hit_handle(st->regions[static_cast<size_t>(st->sel)].rc, p);
            if (h == Handle::none) {
                int idx = hit_test(st->regions, p);
                if (idx >= 0) h = Handle::body;
            }
            SetCursor(LoadCursorW(nullptr, cursor_for_handle(h)));
            return TRUE;
        }

        case WM_DESTROY:
            KillTimer(hwnd, k_timer_sync);
            PostQuitMessage(0);
            return 0;

        case WM_TIMER:
            if (wParam == k_timer_sync && st)
                sync_overlay(st);
            return 0;

        case WM_ERASEBKGND:
            return 1;   // we handle all painting ourselves

        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(hwnd, &ps);
            if (st)
                paint_overlay(st, dc);
            EndPaint(hwnd, &ps);
            return 0;
        }

        // Mouse down: figure out what we're doing (resize / move / create)
        case WM_LBUTTONDOWN: {
            if (!st)
                break;
            SetFocus(hwnd);
            POINT p{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            st->mouse_client = p;
            st->have_mouse   = true;

            const int draw_max_y = draw_height(hwnd);
            if (p.y >= draw_max_y) {
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;  // clicked the status bar, ignore
            }

            // Priority: resize handle > move body > create new
            Handle h = Handle::none;
            if (st->sel >= 0 && st->sel < static_cast<int>(st->regions.size()))
                h = hit_handle(st->regions[static_cast<size_t>(st->sel)].rc, p);

            if (h != Handle::none && h != Handle::body) {
                st->mode           = Mode::resizing;
                st->active_handle  = h;
                st->drag_start_rc  = st->regions[static_cast<size_t>(st->sel)].rc;
                st->drag_anchor    = p;
            } else {
                int idx = hit_test(st->regions, p);
                if (idx >= 0) {
                    st->sel           = idx;
                    st->mode          = Mode::moving;
                    st->drag_start_rc = st->regions[static_cast<size_t>(idx)].rc;
                    st->drag_anchor   = p;
                } else {
                    // Click on empty space = start rubber-banding a new region
                    st->sel         = -1;
                    st->mode        = Mode::creating;
                    st->drag_anchor = p;
                    st->rubber      = rect_from_points(p, p);
                }
            }

            SetCapture(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

        case WM_MOUSEMOVE: {
            if (!st)
                break;
            POINT p{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            st->mouse_client = p;
            st->have_mouse   = true;

            RECT cr{};
            GetClientRect(hwnd, &cr);
            const int cw = cr.right - cr.left;
            const int ch = draw_height(hwnd);

            if (st->mode == Mode::resizing &&
                st->sel >= 0 && st->sel < static_cast<int>(st->regions.size())) {
                // Apply resize from the original rect, not incrementally.
                // This prevents floating-point drift when dragging fast.
                RECT r = st->drag_start_rc;
                apply_resize(r, st->active_handle, p);
                normalize_rect(r);
                clamp_to_overlay(r, cw, ch);
                st->regions[static_cast<size_t>(st->sel)].rc = r;
            }
            else if (st->mode == Mode::moving &&
                     st->sel >= 0 && st->sel < static_cast<int>(st->regions.size())) {
                // Delta from drag start, applied to original rect
                const int dx = p.x - st->drag_anchor.x;
                const int dy = p.y - st->drag_anchor.y;
                RECT r = st->drag_start_rc;
                OffsetRect(&r, dx, dy);
                clamp_to_overlay(r, cw, ch);
                st->regions[static_cast<size_t>(st->sel)].rc = r;
            }
            else if (st->mode == Mode::creating) {
                st->rubber = rect_from_points(st->drag_anchor, p);
            }

            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

        case WM_MOUSELEAVE:
            if (st) {
                st->have_mouse = false;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;

        case WM_LBUTTONUP: {
            if (!st)
                break;

            if (st->mode == Mode::creating) {
                ReleaseCapture();
                normalize_rect(st->rubber);
                const int rw = st->rubber.right - st->rubber.left;
                const int rh = st->rubber.bottom - st->rubber.top;
                // 8px minimum to avoid accidental micro-rects from stray clicks
                if (rw >= 8 && rh >= 8) {
                    DrawnRegion dr{};
                    dr.rc   = st->rubber;
                    dr.type = RegionType::content;
                    const int next_idx = static_cast<int>(st->regions.size()) + 1;
                    if (show_name_dialog(hwnd, dr, true, next_idx)) {
                        st->regions.push_back(dr);
                        st->sel = static_cast<int>(st->regions.size()) - 1;
                    }
                }
            }
            else if (st->mode == Mode::moving || st->mode == Mode::resizing) {
                ReleaseCapture();
                if (st->sel >= 0 && st->sel < static_cast<int>(st->regions.size()))
                    normalize_rect(st->regions[static_cast<size_t>(st->sel)].rc);
            }

            st->mode          = Mode::idle;
            st->active_handle = Handle::none;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

        // Right-click: edit name/type of the region under cursor
        case WM_RBUTTONUP: {
            if (!st)
                break;
            POINT p{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            const int h = hit_test(st->regions, p);
            if (h >= 0) {
                st->sel = h;
                DrawnRegion copy = st->regions[static_cast<size_t>(h)];
                if (show_name_dialog(hwnd, copy, false, 0))
                    st->regions[static_cast<size_t>(h)] = copy;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }

        case WM_KEYDOWN: {
            if (!st)
                break;
            if (wParam == VK_ESCAPE) {
                st->cancelled = true;
                DestroyWindow(hwnd);
                return 0;
            }
            if (wParam == VK_RETURN) {
                if (st->regions.empty()) {
                    MessageBoxW(hwnd, L"Draw at least one region before saving.",
                        L"SilentLens", MB_OK | MB_ICONINFORMATION);
                    return 0;
                }

                RECT cr{};
                GetClientRect(hwnd, &cr);
                const int cw = cr.right - cr.left;
                const int ch = draw_height(hwnd);

                sl::profile::Profile prof;
                build_profile(st->target, st->regions, cw, ch, prof);

                if (sl::profile::save(st->save_path, prof)) {
                    st->saved     = true;
                    st->cancelled = false;
                    MessageBoxW(hwnd, L"Profile saved.", L"SilentLens",
                        MB_OK | MB_ICONINFORMATION);
                    DestroyWindow(hwnd);
                } else {
                    MessageBoxW(hwnd, L"Failed to save profile.", L"SilentLens",
                        MB_OK | MB_ICONERROR);
                }
                return 0;
            }
            if (wParam == VK_DELETE && st->sel >= 0 &&
                st->sel < static_cast<int>(st->regions.size())) {
                st->regions.erase(st->regions.begin() + st->sel);
                st->sel = -1;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            // Spawn new centered region with various shortcuts
            if (wParam == VK_INSERT || wParam == VK_OEM_PLUS ||
                wParam == VK_ADD    || wParam == 'A' || wParam == 'N') {
                spawn_centered_region(st);
            }
            // F = fill selected region to entire window. For when you want
            // to capture everything and don't care about sub-regions.
            if (wParam == 'F' && st->sel >= 0 &&
                st->sel < static_cast<int>(st->regions.size())) {
                RECT cr{};
                GetClientRect(hwnd, &cr);
                const int cw = cr.right - cr.left;
                const int ch = draw_height(hwnd);
                RECT& r = st->regions[static_cast<size_t>(st->sel)].rc;
                r = { 0, 0, cw, ch };
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }

        // Handle DPI changes when dragging to a different monitor
        case WM_DPICHANGED: {
            auto* nrc = reinterpret_cast<RECT*>(lParam);
            if (nrc) {
                SetWindowPos(hwnd, nullptr, nrc->left, nrc->top,
                    nrc->right - nrc->left, nrc->bottom - nrc->top,
                    SWP_NOZORDER | SWP_NOACTIVATE);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }

        default:
            break;
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

// =====================================================================
// Public entry point
// =====================================================================

bool run_editor(HWND target, const std::wstring& save_path)
{
    if (!target || !IsWindow(target))
        return false;

    // GDI+ init. Must stay alive for the entire editor session.
    // If GdiplusStartup fails... well, no drawing for you.
    Gdiplus::GdiplusStartupInput gdi_in;
    ULONG_PTR                    gdi_token = 0;
    if (Gdiplus::GdiplusStartup(&gdi_token, &gdi_in, nullptr) != Gdiplus::Ok)
        return false;

    auto st       = std::make_unique<EditorState>();
    st->target    = target;
    st->save_path = save_path;

    HINSTANCE inst = GetModuleHandleW(nullptr);

    WNDCLASSW wc{};
    wc.lpfnWndProc   = overlay_proc;
    wc.hInstance     = inst;
    wc.lpszClassName = L"SilentLensOverlayW";
    wc.hCursor       = LoadCursorW(nullptr, MAKEINTRESOURCEW(32515));  // cross cursor
    wc.hbrBackground = nullptr;  // we paint everything ourselves

    RegisterClassW(&wc);

    // Position overlay exactly on top of the target's visible bounds
    RECT r{};
    if (!sl::window::get_window_screen_rect(target, &r)) {
        Gdiplus::GdiplusShutdown(gdi_token);
        UnregisterClassW(L"SilentLensOverlayW", inst);
        return false;
    }
    const int ww = r.right - r.left;
    const int hh = r.bottom - r.top;

    // WS_EX_LAYERED for transparency, TOPMOST to stay above target,
    // TOOLWINDOW to keep us out of Alt+Tab and the taskbar
    HWND hwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        L"SilentLensOverlayW",
        L"SilentLens region editor",
        WS_POPUP,
        r.left, r.top, ww, hh,
        nullptr, nullptr, inst,
        st.get());

    if (!hwnd) {
        Gdiplus::GdiplusShutdown(gdi_token);
        UnregisterClassW(L"SilentLensOverlayW", inst);
        return false;
    }

    // Uniform transparency for the whole window. Our GDI+ drawing
    // appears at this alpha level. Simple and it works.
    SetLayeredWindowAttributes(hwnd, 0, k_layer_alpha, LWA_ALPHA);

    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    // Use the AttachThreadInput trick to reliably grab foreground.
    // Without this the overlay floats behind whatever was active
    // and the user can't draw or press Enter. Ask me how I know.
    sl::window::force_to_foreground(hwnd);

    // Standard Win32 message loop. Blocks until DestroyWindow is called.
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    const bool ok = st->saved;

    Gdiplus::GdiplusShutdown(gdi_token);
    UnregisterClassW(L"SilentLensOverlayW", inst);

    return ok;
}

} // namespace sl::overlay
