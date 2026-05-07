#pragma once

#include "profile.hpp"

#include <winrt/Windows.Graphics.Imaging.h>
#include <string>
#include <vector>
#include <optional>
#include <map>

namespace sl::ocr {

struct TextLine {
    std::wstring text;
    float x, y, width, height;
};

struct CaptureResult {
    std::map<std::wstring, std::vector<TextLine>> content_sections;
    std::map<std::wstring, std::vector<TextLine>> chrome_sections;
    std::vector<TextLine> chrome_lines;
    std::vector<TextLine> content_lines;
    int32_t image_width  = 0;
    int32_t image_height = 0;
    float   chrome_cutoff_y = 0;
};

CaptureResult recognize(
    const winrt::Windows::Graphics::Imaging::SoftwareBitmap& bitmap,
    std::wstring_view lang = L"",
    float chrome_height_px = -1.0f,
    const sl::profile::Profile* profile = nullptr);

std::wstring format_result(const CaptureResult& result,
                           bool include_chrome = false,
                           bool has_profile = false);

std::wstring format_scan(const CaptureResult& result,
                         const std::vector<TextLine>& all_lines);

} // namespace sl::ocr
