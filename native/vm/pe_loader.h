#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace rf::vm {

struct PeSection {
    std::string name;
    uint32_t virtual_address = 0;
    uint32_t virtual_size = 0;
    uint32_t raw_offset = 0;
    uint32_t raw_size = 0;
    uint32_t characteristics = 0;
};

struct PeImportDll {
    std::string dll_name;
    uint32_t import_count = 0;
};

struct PeImageInfo {
    bool valid = false;
    std::string error;
    uint32_t image_base = 0;
    uint32_t size_of_image = 0;
    uint32_t entry_point_rva = 0;
    uint32_t timestamp = 0;
    std::vector<PeSection> sections;
    std::vector<PeImportDll> imports;
};

PeImageInfo inspect_pe32(const std::string& path);

} // namespace rf::vm
