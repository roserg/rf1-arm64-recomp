#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace rf::shims {

struct DecodedImage {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> rgba; // RGBA8888, top-to-bottom
    bool valid() const { return width > 0 && height > 0 && rgba.size() == static_cast<size_t>(width) * height * 4; }
};

class VppAssetStore {
public:
    void index_directory(const std::string& game_dir, const std::string& mod_name = "");
    bool read_file(const std::string& filename, std::vector<uint8_t>& out) const;
    DecodedImage load_image(const std::string& filename, int frame_idx = 0) const;

    static DecodedImage decode_tga(const uint8_t* data, size_t size);
    static DecodedImage decode_vbm(const uint8_t* data, size_t size, int frame_idx = 0);

    size_t indexed_count() const { return entries_.size(); }

private:
    void index_vpps_in_dir(const std::string& dir);
    void index_loose_in_dir(const std::string& dir, int depth);

    struct Entry {
        std::string vpp_path;
        uint32_t offset = 0;
        uint32_t size = 0;
    };
    std::string game_dir_;
    std::string mod_name_;
    std::unordered_map<std::string, Entry> entries_;
    std::unordered_map<std::string, std::string> loose_overrides_;
};

} // namespace rf::shims
