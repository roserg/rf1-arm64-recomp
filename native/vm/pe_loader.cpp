#include "pe_loader.h"

#include <cstdio>
#include <cstring>

namespace rf::vm {

namespace {

uint16_t rd16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t rd32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint32_t rva_to_offset(const std::vector<PeSection>& secs, uint32_t rva) {
    for (const auto& s : secs) {
        uint32_t span = s.virtual_size > s.raw_size ? s.virtual_size : s.raw_size;
        if (rva >= s.virtual_address && rva < s.virtual_address + span) {
            return s.raw_offset + (rva - s.virtual_address);
        }
    }
    return 0;
}

} // namespace

PeImageInfo inspect_pe32(const std::string& path) {
    PeImageInfo info;
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
        info.error = "Cannot open " + path;
        return info;
    }
    std::fseek(f, 0, SEEK_END);
    long sz = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (sz < 0x100 || sz > 64 * 1024 * 1024) {
        std::fclose(f);
        info.error = "Unexpected PE file size";
        return info;
    }
    std::vector<uint8_t> buf(static_cast<size_t>(sz));
    if (std::fread(buf.data(), 1, buf.size(), f) != buf.size()) {
        std::fclose(f);
        info.error = "Failed to read PE file";
        return info;
    }
    std::fclose(f);

    if (buf[0] != 'M' || buf[1] != 'Z') {
        info.error = "Missing MZ header";
        return info;
    }
    uint32_t pe_off = rd32(buf.data() + 0x3C);
    if (pe_off + 24 + 96 > buf.size()) {
        info.error = "Invalid PE header offset";
        return info;
    }
    if (std::memcmp(buf.data() + pe_off, "PE\0\0", 4) != 0) {
        info.error = "Missing PE signature";
        return info;
    }

    uint16_t machine = rd16(buf.data() + pe_off + 4);
    if (machine != 0x014C) {
        info.error = "Not an x86-32 PE binary";
        return info;
    }
    uint16_t num_sections = rd16(buf.data() + pe_off + 6);
    info.timestamp = rd32(buf.data() + pe_off + 8);
    uint16_t opt_size = rd16(buf.data() + pe_off + 20);
    size_t opt_off = pe_off + 24;
    if (opt_off + opt_size > buf.size() || rd16(buf.data() + opt_off) != 0x010B) {
        info.error = "Not a PE32 optional header";
        return info;
    }

    info.entry_point_rva = rd32(buf.data() + opt_off + 16);
    info.image_base = rd32(buf.data() + opt_off + 28);
    info.size_of_image = rd32(buf.data() + opt_off + 56);

    uint32_t import_rva = 0;
    if (opt_size >= 112) {
        import_rva = rd32(buf.data() + opt_off + 96 + 8);
    }

    size_t sec_off = opt_off + opt_size;
    for (uint16_t i = 0; i < num_sections; ++i) {
        size_t o = sec_off + static_cast<size_t>(i) * 40;
        if (o + 40 > buf.size()) break;
        PeSection s;
        char name_buf[9] = {};
        std::memcpy(name_buf, buf.data() + o, 8);
        s.name = name_buf;
        s.virtual_size = rd32(buf.data() + o + 8);
        s.virtual_address = rd32(buf.data() + o + 12);
        s.raw_size = rd32(buf.data() + o + 16);
        s.raw_offset = rd32(buf.data() + o + 20);
        s.characteristics = rd32(buf.data() + o + 36);
        info.sections.push_back(s);
    }

    if (import_rva != 0) {
        uint32_t imp_off = rva_to_offset(info.sections, import_rva);
        while (imp_off > 0 && imp_off + 20 <= buf.size()) {
            uint32_t orig_thunk = rd32(buf.data() + imp_off);
            uint32_t name_rva = rd32(buf.data() + imp_off + 12);
            uint32_t first_thunk = rd32(buf.data() + imp_off + 16);
            if (orig_thunk == 0 && name_rva == 0 && first_thunk == 0) break;

            uint32_t name_off = rva_to_offset(info.sections, name_rva);
            PeImportDll dll;
            if (name_off > 0 && name_off < buf.size()) {
                dll.dll_name = reinterpret_cast<const char*>(buf.data() + name_off);
            }
            uint32_t thunk_rva = orig_thunk ? orig_thunk : first_thunk;
            uint32_t thunk_off = rva_to_offset(info.sections, thunk_rva);
            while (thunk_off > 0 && thunk_off + 4 <= buf.size()) {
                uint32_t entry = rd32(buf.data() + thunk_off);
                if (entry == 0) break;
                dll.import_count++;
                thunk_off += 4;
            }
            info.imports.push_back(dll);
            imp_off += 20;
        }
    }

    info.valid = true;
    return info;
}

} // namespace rf::vm
