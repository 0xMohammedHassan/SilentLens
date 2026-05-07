#include "ocr.hpp"

#include <winrt/Windows.Media.Ocr.h>
#include <winrt/Windows.Globalization.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>

#include <algorithm>
#include <sstream>
#include <iomanip>
#include <stdexcept>
#include <cmath>

namespace sl::ocr {

static float detect_chrome_boundary(
    const std::vector<TextLine>& lines,
    int32_t image_height,
    float known_chrome_px)
{
    if (known_chrome_px > 0)
        return known_chrome_px;

    float scan_limit = image_height * 0.20f;
    float fallback   = image_height * 0.08f;

    if (lines.empty())
        return fallback;

    std::vector<float> bottoms;
    for (auto& l : lines) {
        float bottom = l.y + l.height;
        if (bottom < scan_limit)
            bottoms.push_back(bottom);
    }

    if (bottoms.size() < 2)
        return fallback;

    std::sort(bottoms.begin(), bottoms.end());

    float best_gap = 0;
    float best_cutoff = fallback;
    for (size_t i = 1; i < bottoms.size(); ++i) {
        float gap = bottoms[i] - bottoms[i - 1];
        if (gap > best_gap) {
            best_gap = gap;
            best_cutoff = (bottoms[i - 1] + bottoms[i]) / 2.0f;
        }
    }

    if (best_gap > 5.0f)
        return best_cutoff;

    return fallback;
}

static std::vector<TextLine> extract_lines(
    const winrt::Windows::Media::Ocr::OcrResult& ocr_result)
{
    std::vector<TextLine> lines;
    for (auto const& line : ocr_result.Lines()) {
        TextLine tl;
        tl.text = std::wstring(line.Text());

        float min_x = 1e9f, min_y = 1e9f;
        float max_x = 0, max_y = 0;
        for (auto const& word : line.Words()) {
            auto r = word.BoundingRect();
            min_x = (std::min)(min_x, r.X);
            min_y = (std::min)(min_y, r.Y);
            max_x = (std::max)(max_x, r.X + r.Width);
            max_y = (std::max)(max_y, r.Y + r.Height);
        }
        tl.x = min_x;
        tl.y = min_y;
        tl.width  = max_x - min_x;
        tl.height = max_y - min_y;

        lines.push_back(std::move(tl));
    }
    return lines;
}

CaptureResult recognize(
    const winrt::Windows::Graphics::Imaging::SoftwareBitmap& bitmap,
    std::wstring_view lang,
    float chrome_height_px,
    const sl::profile::Profile* profile)
{
    namespace wmo = winrt::Windows::Media::Ocr;
    namespace wg  = winrt::Windows::Globalization;

    wmo::OcrEngine engine{ nullptr };

    if (!lang.empty())
        engine = wmo::OcrEngine::TryCreateFromLanguage(wg::Language(lang));

    if (!engine) {
        auto langs = wmo::OcrEngine::AvailableRecognizerLanguages();
        if (langs.Size() > 0)
            engine = wmo::OcrEngine::TryCreateFromLanguage(langs.GetAt(0));
    }

    if (!engine)
        throw std::runtime_error(
            "No OCR engine available. Install a language pack (Settings > Language).");

    auto ocr_result = engine.RecognizeAsync(bitmap).get();

    CaptureResult result;
    result.image_width  = bitmap.PixelWidth();
    result.image_height = bitmap.PixelHeight();

    auto all_lines = extract_lines(ocr_result);

    if (profile && !profile->regions.empty()) {
        float iw = static_cast<float>(result.image_width);
        float ih = static_cast<float>(result.image_height);

        for (auto& tl : all_lines) {
            float cx = tl.x + tl.width * 0.5f;
            float cy = tl.y + tl.height * 0.5f;

            auto type = sl::profile::classify_point(*profile, cx, cy, iw, ih);

            if (type == sl::profile::RegionType::ignore)
                continue;

            float nx = cx / iw, ny = cy / ih;

            if (type == sl::profile::RegionType::chrome) {
                result.chrome_lines.push_back(tl);
                for (auto& r : profile->regions) {
                    if (r.type == sl::profile::RegionType::chrome &&
                        nx >= r.x && nx <= r.x + r.w &&
                        ny >= r.y && ny <= r.y + r.h) {
                        result.chrome_sections[r.name].push_back(tl);
                        break;
                    }
                }
            } else {
                result.content_lines.push_back(tl);
                for (auto& r : profile->regions) {
                    if (r.type == sl::profile::RegionType::content &&
                        nx >= r.x && nx <= r.x + r.w &&
                        ny >= r.y && ny <= r.y + r.h) {
                        result.content_sections[r.name].push_back(tl);
                        break;
                    }
                }
            }
        }
    } else {
        result.chrome_cutoff_y = detect_chrome_boundary(
            all_lines, result.image_height, chrome_height_px);

        for (auto& tl : all_lines) {
            if (tl.y + tl.height * 0.5f < result.chrome_cutoff_y)
                result.chrome_lines.push_back(std::move(tl));
            else
                result.content_lines.push_back(std::move(tl));
        }
    }

    return result;
}

static void format_lines(std::wostringstream& ss,
                         const std::vector<TextLine>& lines)
{
    float prev_bottom = -1;
    for (auto& l : lines) {
        if (prev_bottom > 0 && (l.y - prev_bottom) > l.height * 0.8f)
            ss << L"\n";
        ss << L"  " << l.text << L"\n";
        prev_bottom = l.y + l.height;
    }
}

std::wstring format_result(const CaptureResult& result,
                           bool include_chrome,
                           bool has_profile)
{
    std::wostringstream ss;

    if (has_profile && (!result.content_sections.empty() ||
                         !result.chrome_sections.empty())) {
        if (include_chrome) {
            for (auto& [name, lines] : result.chrome_sections) {
                ss << L"[" << name << L"]\n";
                format_lines(ss, lines);
                ss << L"\n";
            }
        }
        for (auto& [name, lines] : result.content_sections) {
            ss << L"[" << name << L"]\n";
            format_lines(ss, lines);
            ss << L"\n";
        }
    } else {
        if (include_chrome && !result.chrome_lines.empty()) {
            ss << L"[Chrome]\n";
            format_lines(ss, result.chrome_lines);
            ss << L"\n";
        }

        if (result.content_lines.empty()) {
            ss << L"(no text content detected)\n";
        } else {
            ss << L"[Content]\n";
            format_lines(ss, result.content_lines);
        }
    }

    return ss.str();
}

std::wstring format_scan(const CaptureResult& result,
                         const std::vector<TextLine>& /*unused*/)
{
    std::wostringstream ss;
    float iw = static_cast<float>(result.image_width);
    float ih = static_cast<float>(result.image_height);

    ss << L"=== Scan Results ===\n";
    ss << L"Image: " << result.image_width << L"x" << result.image_height << L"\n";
    ss << L"Chrome cutoff: y=" << std::fixed << std::setprecision(0)
       << result.chrome_cutoff_y << L"px ("
       << std::setprecision(1) << (result.chrome_cutoff_y / ih * 100.0f) << L"%)\n\n";

    ss << std::setprecision(3);

    auto print_section = [&](const wchar_t* label,
                             const std::vector<TextLine>& lines) {
        if (lines.empty()) return;
        ss << L"--- " << label << L" ---\n";
        for (auto& l : lines) {
            float nx = l.x / iw, ny = l.y / ih;
            float nw = l.width / iw, nh = l.height / ih;
            ss << L"  [" << std::setw(5) << static_cast<int>(l.y) << L"px | "
               << std::setw(5) << std::setprecision(1) << (ny * 100.0f) << L"%]  "
               << L"(x=" << std::setprecision(3) << nx
               << L" y=" << ny
               << L" w=" << nw
               << L" h=" << nh << L")  "
               << l.text << L"\n";
        }
        ss << L"\n";
    };

    print_section(L"Chrome", result.chrome_lines);
    print_section(L"Content", result.content_lines);

    ss << L"Tip: Use the x/y/w/h percentages above to build a profile JSON.\n"
       << L"     Regions with type \"content\" are extracted, \"chrome\" is UI,\n"
       << L"     \"ignore\" is skipped entirely.\n";

    return ss.str();
}

} // namespace sl::ocr
