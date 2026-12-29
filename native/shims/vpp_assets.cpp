#include "vpp_assets.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>

namespace rf::shims {

namespace {

std::string to_lower(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

bool ends_with_ci(const std::string& s, const char* suf) {
    size_t n = std::strlen(suf);
    if (s.size() < n) return false;
    return to_lower(s.substr(s.size() - n)) == to_lower(suf);
}

uint16_t rd16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t rd32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint32_t align2048(uint32_t v) {
    return (v + 2047u) & ~2047u;
}

static std::string find_subdir_ci(const std::string& parent, const std::string& name) {
    DIR* d = opendir(parent.c_str());
    if (!d) return {};
    std::string want = to_lower(name);
    std::string found;
    while (struct dirent* ent = readdir(d)) {
        if (to_lower(ent->d_name) == want) {
            std::string full = parent + "/" + ent->d_name;
            struct stat st {};
            if (stat(full.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
                found = full;
                break;
            }
        }
    }
    closedir(d);
    return found;
}

} // namespace

void VppAssetStore::index_vpps_in_dir(const std::string& dir) {
    if (dir.empty()) return;
    DIR* d = opendir(dir.c_str());
    if (!d) return;

    std::vector<std::string> vpps;
    while (struct dirent* ent = readdir(d)) {
        std::string name(ent->d_name);
        if (ends_with_ci(name, ".vpp")) {
            vpps.push_back(dir + "/" + name);
        }
    }
    closedir(d);
    std::sort(vpps.begin(), vpps.end());

    for (const auto& path : vpps) {
        FILE* f = std::fopen(path.c_str(), "rb");
        if (!f) continue;
        uint32_t hdr[4] = {};
        if (std::fread(hdr, sizeof(uint32_t), 4, f) != 4 || hdr[0] != 0x51890ACEu || hdr[1] != 1u) {
            std::fclose(f);
            continue;
        }
        uint32_t count = hdr[2];
        if (count == 0 || count > 100000) {
            std::fclose(f);
            continue;
        }
        std::fseek(f, 0x800, SEEK_SET);
        std::vector<uint8_t> dir_buf(count * 64u);
        if (std::fread(dir_buf.data(), 1, dir_buf.size(), f) != dir_buf.size()) {
            std::fclose(f);
            continue;
        }
        std::fclose(f);

        uint32_t cur_off = 0x800u + align2048(count * 64u);
        for (uint32_t i = 0; i < count; ++i) {
            const uint8_t* e = dir_buf.data() + i * 64u;
            char name_buf[61] = {};
            std::memcpy(name_buf, e, 60);
            uint32_t sz = rd32(e + 60);
            std::string key = to_lower(name_buf);
            if (!key.empty()) {
                entries_[key] = { path, cur_off, sz };
            }
            cur_off += align2048(sz);
        }
    }
}

void VppAssetStore::index_loose_in_dir(const std::string& dir, int depth) {
    if (dir.empty() || depth < 0) return;
    DIR* d = opendir(dir.c_str());
    if (!d) return;
    while (struct dirent* ent = readdir(d)) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
        std::string full = dir + "/" + ent->d_name;
        struct stat st {};
        if (stat(full.c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (depth > 0) index_loose_in_dir(full, depth - 1);
        } else if (S_ISREG(st.st_mode) && !ends_with_ci(ent->d_name, ".vpp")) {
            loose_overrides_[to_lower(ent->d_name)] = full;
        }
    }
    closedir(d);
}

void VppAssetStore::index_directory(const std::string& game_dir, const std::string& mod_name) {
    game_dir_ = game_dir;
    mod_name_ = mod_name;
    entries_.clear();
    loose_overrides_.clear();
    if (game_dir.empty()) return;

    // 1. Base game VPPs
    index_vpps_in_dir(game_dir);

    // 2. Custom levels VPPs & loose assets (user_maps/single & user_maps/multi)
    std::string um = find_subdir_ci(game_dir, "user_maps");
    if (!um.empty()) {
        std::string um_single = find_subdir_ci(um, "single");
        std::string um_multi = find_subdir_ci(um, "multi");
        if (!um_single.empty()) {
            index_vpps_in_dir(um_single);
            index_loose_in_dir(um_single, 1);
        }
        if (!um_multi.empty()) {
            index_vpps_in_dir(um_multi);
            index_loose_in_dir(um_multi, 1);
        }
    }

    // 3. Active mod VPPs & loose override files (highest priority, matches RF -mod <name>)
    if (!mod_name.empty()) {
        std::string mods_dir = find_subdir_ci(game_dir, "mods");
        if (!mods_dir.empty()) {
            std::string mod_dir = find_subdir_ci(mods_dir, mod_name);
            if (!mod_dir.empty()) {
                index_vpps_in_dir(mod_dir);
                index_loose_in_dir(mod_dir, 2);
            }
        }
    }
}

bool VppAssetStore::read_file(const std::string& filename, std::vector<uint8_t>& out) const {
    if (filename.empty()) return false;
    std::string key = to_lower(filename);
    // Strip any path prefix
    size_t slash = key.find_last_of("\\/");
    if (slash != std::string::npos) key = key.substr(slash + 1);

    auto read_host = [&](const std::string& path) -> bool {
        FILE* f = std::fopen(path.c_str(), "rb");
        if (!f) return false;
        std::fseek(f, 0, SEEK_END);
        long sz = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        if (sz <= 0) {
            std::fclose(f);
            return false;
        }
        out.resize(static_cast<size_t>(sz));
        size_t got = std::fread(out.data(), 1, out.size(), f);
        std::fclose(f);
        return got == out.size();
    };

    // 1. Loose files in active mod / user_maps take highest priority
    auto lit = loose_overrides_.find(key);
    if (lit != loose_overrides_.end()) {
        if (read_host(lit->second)) return true;
    }

    // 2. Indexed VPP archives (mod VPPs > user_maps VPPs > base VPPs)
    auto it = entries_.find(key);
    if (it != entries_.end()) {
        FILE* f = std::fopen(it->second.vpp_path.c_str(), "rb");
        if (!f) return false;
        std::fseek(f, static_cast<long>(it->second.offset), SEEK_SET);
        out.resize(it->second.size);
        size_t got = std::fread(out.data(), 1, out.size(), f);
        std::fclose(f);
        return got == out.size();
    }

    // 3. Fallback: loose file in game_dir
    if (!game_dir_.empty()) {
        if (read_host(game_dir_ + "/" + filename)) return true;
    }
    return false;
}

DecodedImage VppAssetStore::decode_tga(const uint8_t* data, size_t size) {
    DecodedImage img;
    if (size < 18) return img;

    uint8_t id_len = data[0];
    uint8_t cmap_type = data[1];
    uint8_t img_type = data[2];
    uint16_t cmap_len = rd16(data + 5);
    uint8_t cmap_bpp = data[7];
    uint16_t w = rd16(data + 12);
    uint16_t h = rd16(data + 14);
    uint8_t bpp = data[16];
    uint8_t desc = data[17];
    bool top_down = (desc & 0x20u) != 0;

    if (w == 0 || h == 0 || w > 4096 || h > 4096) return img;

    size_t pos = 18u + id_len;
    const uint8_t* cmap = nullptr;
    size_t cmap_bytes = 0;
    if (cmap_type == 1) {
        cmap = data + pos;
        cmap_bytes = static_cast<size_t>(cmap_len) * ((cmap_bpp + 7u) / 8u);
        pos += cmap_bytes;
    }
    if (pos >= size) return img;

    int bytes_per_px = (bpp + 7) / 8;
    if (bytes_per_px < 1 || bytes_per_px > 4) return img;

    size_t total_px = static_cast<size_t>(w) * h;
    std::vector<uint8_t> raw(total_px * static_cast<size_t>(bytes_per_px), 0);

    bool is_rle = (img_type == 9 || img_type == 10 || img_type == 11);
    if (!is_rle) {
        size_t need = raw.size();
        size_t avail = size - pos;
        std::memcpy(raw.data(), data + pos, std::min(need, avail));
    } else {
        size_t px = 0;
        while (px < total_px && pos < size) {
            uint8_t hdr = data[pos++];
            size_t count = static_cast<size_t>((hdr & 0x7Fu) + 1u);
            if (hdr & 0x80u) {
                if (pos + bytes_per_px > size) break;
                for (size_t i = 0; i < count && px < total_px; ++i, ++px) {
                    std::memcpy(raw.data() + px * bytes_per_px, data + pos, bytes_per_px);
                }
                pos += bytes_per_px;
            } else {
                for (size_t i = 0; i < count && px < total_px; ++i, ++px) {
                    if (pos + bytes_per_px > size) break;
                    std::memcpy(raw.data() + px * bytes_per_px, data + pos, bytes_per_px);
                    pos += bytes_per_px;
                }
            }
        }
    }

    img.width = w;
    img.height = h;
    img.rgba.resize(total_px * 4u);

    auto convert_px = [&](const uint8_t* src, uint8_t* dst) {
        if ((img_type == 1 || img_type == 9) && cmap && cmap_len > 0) {
            uint8_t idx = src[0];
            size_t cb = (cmap_bpp + 7u) / 8u;
            if (idx < cmap_len && (idx + 1u) * cb <= cmap_bytes) {
                const uint8_t* c = cmap + idx * cb;
                if (cb >= 3) {
                    dst[0] = c[2]; dst[1] = c[1]; dst[2] = c[0];
                    dst[3] = (cb == 4) ? c[3] : 255;
                    // RF color key magenta (255,0,255) or index 255 transparency if paletted
                    if (dst[0] == 255 && dst[1] == 0 && dst[2] == 255) dst[3] = 0;
                    return;
                }
            }
            dst[0] = dst[1] = dst[2] = 0; dst[3] = 255;
        } else if (img_type == 3 || img_type == 11) {
            dst[0] = dst[1] = dst[2] = src[0];
            dst[3] = 255;
        } else if (bytes_per_px == 4) {
            dst[0] = src[2]; dst[1] = src[1]; dst[2] = src[0]; dst[3] = src[3];
        } else if (bytes_per_px == 3) {
            dst[0] = src[2]; dst[1] = src[1]; dst[2] = src[0]; dst[3] = 255;
        } else if (bytes_per_px == 2) {
            uint16_t v = rd16(src);
            dst[0] = static_cast<uint8_t>(((v >> 10) & 31) * 255 / 31);
            dst[1] = static_cast<uint8_t>(((v >> 5) & 31) * 255 / 31);
            dst[2] = static_cast<uint8_t>((v & 31) * 255 / 31);
            dst[3] = (v & 0x8000u) ? 255 : 0;
        } else {
            dst[0] = dst[1] = dst[2] = src[0]; dst[3] = 255;
        }
    };

    for (uint16_t y = 0; y < h; ++y) {
        uint16_t dst_y = top_down ? y : static_cast<uint16_t>(h - 1 - y);
        for (uint16_t x = 0; x < w; ++x) {
            const uint8_t* src = raw.data() + (static_cast<size_t>(y) * w + x) * bytes_per_px;
            uint8_t* dst = img.rgba.data() + (static_cast<size_t>(dst_y) * w + x) * 4u;
            convert_px(src, dst);
        }
    }
    return img;
}

DecodedImage VppAssetStore::decode_vbm(const uint8_t* data, size_t size, int frame_idx) {
    DecodedImage img;
    if (size < 32) return img;
    if (rd32(data) != 0x6D62762Eu) return img; // ".vbm"

    uint32_t w = rd32(data + 8);
    uint32_t h = rd32(data + 12);
    uint32_t fmt = rd32(data + 16); // 0=1555, 1=4444, 2=565
    // VBM header: +20 is fps, +24 is num_frames, +28 is num_mips
    uint32_t num_frames = rd32(data + 24);
    uint32_t num_mips = rd32(data + 28);
    if (w == 0 || h == 0 || w > 4096 || h > 4096) return img;
    if (num_frames == 0) num_frames = 1;
    uint32_t f = (frame_idx > 0) ? (static_cast<uint32_t>(frame_idx) % num_frames) : 0u;

    // Compute per-frame byte size including any stored mip levels
    size_t frame_bytes = 0;
    uint32_t mw = w, mh = h;
    for (uint32_t m = 0; m <= num_mips; ++m) {
        frame_bytes += static_cast<size_t>(mw) * mh * 2u;
        mw = std::max(1u, mw >> 1);
        mh = std::max(1u, mh >> 1);
    }

    size_t total_px = static_cast<size_t>(w) * h;
    size_t frame_off = 32u + static_cast<size_t>(f) * frame_bytes;
    if (frame_off + total_px * 2u > size) {
        frame_off = 32u;
        if (frame_off + total_px * 2u > size) return img;
    }

    img.width = static_cast<int>(w);
    img.height = static_cast<int>(h);
    img.rgba.resize(total_px * 4u);
    const uint8_t* src = data + frame_off;

    for (size_t i = 0; i < total_px; ++i) {
        uint16_t v = rd16(src + i * 2u);
        uint8_t* d = img.rgba.data() + i * 4u;
        if (fmt == 0) { // CF_1555 (Volition VBM stores bit 15 inverted: 0=opaque, 1=transparent; RF XORs 0x8000 at 0x0051141C)
            d[0] = static_cast<uint8_t>(((v >> 10) & 31) * 255 / 31);
            d[1] = static_cast<uint8_t>(((v >> 5) & 31) * 255 / 31);
            d[2] = static_cast<uint8_t>((v & 31) * 255 / 31);
            d[3] = (v & 0x8000u) ? 0 : 255;
        } else if (fmt == 1) { // CF_4444
            d[0] = static_cast<uint8_t>(((v >> 8) & 15) * 17);
            d[1] = static_cast<uint8_t>(((v >> 4) & 15) * 17);
            d[2] = static_cast<uint8_t>((v & 15) * 17);
            d[3] = static_cast<uint8_t>(((v >> 12) & 15) * 17);
        } else { // CF_565
            d[0] = static_cast<uint8_t>(((v >> 11) & 31) * 255 / 31);
            d[1] = static_cast<uint8_t>(((v >> 5) & 63) * 255 / 63);
            d[2] = static_cast<uint8_t>((v & 31) * 255 / 31);
            d[3] = 255;
        }
    }
    return img;
}

DecodedImage VppAssetStore::load_image(const std::string& filename, int frame_idx) const {
    std::vector<uint8_t> bytes;
    if (!read_file(filename, bytes) || bytes.empty()) return {};
    if (ends_with_ci(filename, ".vbm") || (bytes.size() >= 4 && rd32(bytes.data()) == 0x6D62762Eu)) {
        return decode_vbm(bytes.data(), bytes.size(), frame_idx);
    }
    return decode_tga(bytes.data(), bytes.size());
}

} // namespace rf::shims
