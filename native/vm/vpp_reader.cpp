#include "vpp_reader.h"

#include <cstdio>
#include <cstring>
#include <dirent.h>

namespace rf::vm {

namespace {

bool ends_with_ci(const std::string& s, const char* suffix) {
    size_t slen = std::strlen(suffix);
    if (s.size() < slen) return false;
    for (size_t i = 0; i < slen; ++i) {
        char a = s[s.size() - slen + i];
        char b = suffix[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

} // namespace

VppScanResult scan_vpp_directory(const std::string& dir_path) {
    VppScanResult res;
    if (dir_path.empty()) return res;
    DIR* d = opendir(dir_path.c_str());
    if (!d) return res;

    while (struct dirent* ent = readdir(d)) {
        std::string name(ent->d_name);
        if (!ends_with_ci(name, ".vpp")) continue;
        std::string full = dir_path + "/" + name;
        FILE* f = std::fopen(full.c_str(), "rb");
        if (!f) continue;
        uint32_t hdr[4] = {};
        if (std::fread(hdr, sizeof(uint32_t), 4, f) == 4) {
            // Red Faction VPP v1 magic: 0x51890ACE
            if (hdr[0] == 0x51890ACEu && hdr[1] == 1u) {
                res.pack_count++;
                res.total_entries += hdr[2];
            }
        }
        std::fclose(f);
    }
    closedir(d);
    return res;
}

} // namespace rf::vm
