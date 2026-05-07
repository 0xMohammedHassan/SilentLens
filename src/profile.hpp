#pragma once

#include <string>
#include <vector>
#include <optional>

namespace sl::profile {

enum class RegionType { content, chrome, ignore };

struct Region {
    std::wstring name;
    RegionType   type = RegionType::content;
    float x = 0, y = 0, w = 1, h = 1;  // percentage 0.0–1.0
};

struct Profile {
    std::wstring              name;
    std::wstring              match_title;
    std::vector<Region>       regions;
};

std::optional<Profile> load(const std::wstring& path);
bool                   save(const std::wstring& path, const Profile& profile);

RegionType classify_point(const Profile& profile,
                          float px, float py,
                          float img_w, float img_h);

std::wstring region_type_str(RegionType t);

} // namespace sl::profile
