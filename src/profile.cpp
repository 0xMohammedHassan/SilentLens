#include "profile.hpp"

#include <Windows.h>
#include <fstream>
#include <sstream>
#include <algorithm>
#include <stdexcept>

namespace sl::profile {

// Minimal JSON parser — avoids external deps (nlohmann, rapidjson).
// Only handles the flat profile schema we define.

static std::string wide_to_utf8(const std::wstring& ws) {
    if (ws.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(),
        static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(),
        static_cast<int>(ws.size()), s.data(), n, nullptr, nullptr);
    return s;
}

static std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(),
        static_cast<int>(s.size()), nullptr, 0);
    std::wstring ws(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(),
        static_cast<int>(s.size()), ws.data(), n);
    return ws;
}

static void skip_ws(const std::string& s, size_t& i) {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' ||
           s[i] == '\r' || s[i] == '\n'))
        ++i;
}

static std::string parse_string(const std::string& s, size_t& i) {
    if (s[i] != '"') throw std::runtime_error("expected '\"'");
    ++i;
    std::string result;
    while (i < s.size() && s[i] != '"') {
        if (s[i] == '\\' && i + 1 < s.size()) {
            ++i;
            result += s[i];
        } else {
            result += s[i];
        }
        ++i;
    }
    if (i < s.size()) ++i;
    return result;
}

static float parse_number(const std::string& s, size_t& i) {
    size_t start = i;
    while (i < s.size() && (s[i] == '-' || s[i] == '.' ||
           (s[i] >= '0' && s[i] <= '9')))
        ++i;
    return std::stof(s.substr(start, i - start));
}

static Region parse_region(const std::string& s, size_t& i) {
    Region r;
    if (s[i] != '{') throw std::runtime_error("expected '{'");
    ++i;
    while (i < s.size() && s[i] != '}') {
        skip_ws(s, i);
        if (s[i] == '}') break;
        std::string key = parse_string(s, i);
        skip_ws(s, i);
        if (s[i] == ':') ++i;
        skip_ws(s, i);

        if (key == "name")       r.name = utf8_to_wide(parse_string(s, i));
        else if (key == "type") {
            auto t = parse_string(s, i);
            if (t == "chrome")      r.type = RegionType::chrome;
            else if (t == "ignore") r.type = RegionType::ignore;
            else                    r.type = RegionType::content;
        }
        else if (key == "x") r.x = parse_number(s, i);
        else if (key == "y") r.y = parse_number(s, i);
        else if (key == "w") r.w = parse_number(s, i);
        else if (key == "h") r.h = parse_number(s, i);
        else { parse_string(s, i); } // skip unknown

        skip_ws(s, i);
        if (s[i] == ',') ++i;
    }
    if (i < s.size()) ++i;
    return r;
}

std::optional<Profile> load(const std::wstring& path)
{
    std::ifstream ifs(path);
    if (!ifs) return std::nullopt;

    std::string json((std::istreambuf_iterator<char>(ifs)),
                      std::istreambuf_iterator<char>());
    ifs.close();

    Profile prof;
    size_t i = 0;
    skip_ws(json, i);
    if (json[i] != '{') return std::nullopt;
    ++i;

    while (i < json.size() && json[i] != '}') {
        skip_ws(json, i);
        if (json[i] == '}') break;
        std::string key = parse_string(json, i);
        skip_ws(json, i);
        if (json[i] == ':') ++i;
        skip_ws(json, i);

        if (key == "name")        prof.name = utf8_to_wide(parse_string(json, i));
        else if (key == "match_title") prof.match_title = utf8_to_wide(parse_string(json, i));
        else if (key == "regions") {
            if (json[i] != '[') throw std::runtime_error("expected '['");
            ++i;
            while (i < json.size() && json[i] != ']') {
                skip_ws(json, i);
                if (json[i] == ']') break;
                prof.regions.push_back(parse_region(json, i));
                skip_ws(json, i);
                if (json[i] == ',') ++i;
            }
            if (i < json.size()) ++i;
        }
        else {
            // skip unknown value
            if (json[i] == '"') parse_string(json, i);
            else parse_number(json, i);
        }

        skip_ws(json, i);
        if (json[i] == ',') ++i;
    }

    return prof;
}

bool save(const std::wstring& path, const Profile& profile)
{
    std::ofstream ofs(path);
    if (!ofs) return false;

    ofs << "{\n";
    ofs << "  \"name\": \"" << wide_to_utf8(profile.name) << "\",\n";
    ofs << "  \"match_title\": \"" << wide_to_utf8(profile.match_title) << "\",\n";
    ofs << "  \"regions\": [\n";

    for (size_t i = 0; i < profile.regions.size(); ++i) {
        auto& r = profile.regions[i];
        std::string type_s;
        switch (r.type) {
            case RegionType::chrome:  type_s = "chrome";  break;
            case RegionType::ignore:  type_s = "ignore";  break;
            default:                  type_s = "content"; break;
        }
        ofs << "    { \"name\": \"" << wide_to_utf8(r.name)
            << "\", \"type\": \"" << type_s
            << "\", \"x\": " << r.x
            << ", \"y\": " << r.y
            << ", \"w\": " << r.w
            << ", \"h\": " << r.h
            << " }";
        if (i + 1 < profile.regions.size()) ofs << ",";
        ofs << "\n";
    }

    ofs << "  ]\n}\n";
    ofs.close();
    return true;
}

RegionType classify_point(const Profile& profile,
                          float px, float py,
                          float img_w, float img_h)
{
    float nx = px / img_w;
    float ny = py / img_h;

    for (auto& r : profile.regions) {
        if (nx >= r.x && nx <= r.x + r.w &&
            ny >= r.y && ny <= r.y + r.h)
            return r.type;
    }

    return RegionType::content;
}

std::wstring region_type_str(RegionType t)
{
    switch (t) {
        case RegionType::chrome:  return L"chrome";
        case RegionType::ignore:  return L"ignore";
        default:                  return L"content";
    }
}

} // namespace sl::profile
