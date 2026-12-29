#pragma once

#include <cstdint>
#include <string>

namespace rf::vm {

struct VppScanResult {
    uint32_t pack_count = 0;
    uint32_t total_entries = 0;
};

VppScanResult scan_vpp_directory(const std::string& dir_path);

} // namespace rf::vm
