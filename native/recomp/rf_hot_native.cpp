#include "rf_recomp_rt.h"

#include <cctype>
#include <cstring>
#include <string>

namespace rf::recomp {

namespace {

inline int ascii_tolower(unsigned char c) {
    return (c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c;
}

std::string strip_ext_lower(const char* s) {
    std::string out;
    if (!s) return out;
    const char* dot = std::strrchr(s, '.');
    size_t len = dot ? static_cast<size_t>(dot - s) : std::strlen(s);
    out.resize(len);
    for (size_t i = 0; i < len; ++i) {
        out[i] = static_cast<char>(ascii_tolower(static_cast<unsigned char>(s[i])));
    }
    return out;
}

void ensure_crc32_table(rf::vm::RfVm& vm) {
    if (vm.read_u8(0x01EA5744u) != 0) return;
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int b = 0; b < 8; ++b) {
            c = (c & 1u) ? ((c >> 1) ^ 0xEDB88320u) : (c >> 1);
        }
        vm.write_u32(0x01EA5344u + i * 4u, c);
    }
    vm.write_u8(0x01EA5744u, 1);
}

} // namespace

void register_hot_native_functions(rf::vm::RfVm& vm) {
    // 0x0055F150: __thiscall uint32_t Crc32::update(const void* data, uint32_t len) -> ret 8
    vm.hook_guest_address(0x0055F150u, "native_crc32_update", [](rf::vm::RfVm& v, uint32_t) {
        uint32_t this_va = v.reg32(rf::vm::X86_REG_ECX);
        uint32_t data_va = v.stack_arg(0);
        uint32_t len = v.stack_arg(1);
        ensure_crc32_table(v);
        uint32_t crc = v.read_u32(this_va);
        if (len > 0) {
            const uint8_t* src = v.translate_ptr(data_va, len);
            const uint32_t* tbl = reinterpret_cast<const uint32_t*>(v.translate_ptr(0x01EA5344u, 1024));
            if (src && tbl) {
                for (uint32_t i = 0; i < len; ++i) {
                    crc = (crc >> 8) ^ tbl[(crc ^ src[i]) & 0xFFu];
                }
            } else {
                for (uint32_t i = 0; i < len; ++i) {
                    uint8_t b = v.read_u8(data_va + i);
                    uint32_t t = v.read_u32(0x01EA5344u + ((crc ^ b) & 0xFFu) * 4u);
                    crc = (crc >> 8) ^ t;
                }
            }
            v.write_u32(this_va, crc);
        }
        v.ret_stdcall(crc, 2);
    });

    // 0x00574B9C: __cdecl void qsort_swap(uint8_t* a, uint8_t* b, uint32_t width)
    vm.hook_guest_address(0x00574B9Cu, "native_qsort_swap", [](rf::vm::RfVm& v, uint32_t) {
        uint32_t a_va = v.stack_arg(0);
        uint32_t b_va = v.stack_arg(1);
        uint32_t w = v.stack_arg(2);
        if (a_va != b_va && w > 0) {
            uint8_t* pa = v.translate_ptr(a_va, w);
            uint8_t* pb = v.translate_ptr(b_va, w);
            if (pa && pb) {
                for (uint32_t i = 0; i < w; ++i) {
                    uint8_t tmp = pa[i];
                    pa[i] = pb[i];
                    pb[i] = tmp;
                }
            }
        }
        v.ret_cdecl(0);
    });

    // 0x00573A10: __cdecl char* strncpy(char* dst, const char* src, size_t n)
    vm.hook_guest_address(0x00573A10u, "native_strncpy", [](rf::vm::RfVm& v, uint32_t) {
        uint32_t dst_va = v.stack_arg(0);
        uint32_t src_va = v.stack_arg(1);
        uint32_t n = v.stack_arg(2);
        if (n > 0) {
            uint8_t* dst = v.translate_ptr(dst_va, n);
            const uint8_t* src = v.translate_ptr(src_va, 1);
            if (dst && src) {
                uint32_t i = 0;
                for (; i < n && src[i] != 0; ++i) dst[i] = src[i];
                for (; i < n; ++i) dst[i] = 0;
            }
        }
        v.ret_cdecl(dst_va);
    });

    // 0x00575410: __cdecl const char* strchr(const char* s, int ch)
    vm.hook_guest_address(0x00575410u, "native_strchr", [](rf::vm::RfVm& v, uint32_t) {
        uint32_t s_va = v.stack_arg(0);
        uint8_t ch = static_cast<uint8_t>(v.stack_arg(1) & 0xFFu);
        uint32_t res = 0;
        if (const uint8_t* p = v.translate_ptr(s_va, 1)) {
            for (uint32_t i = 0;; ++i) {
                if (p[i] == ch) { res = s_va + i; break; }
                if (p[i] == 0) break;
            }
        }
        v.ret_cdecl(res);
    });

    // 0x00573B10: __cdecl const char* strrchr(const char* s, int ch)
    vm.hook_guest_address(0x00573B10u, "native_strrchr", [](rf::vm::RfVm& v, uint32_t) {
        uint32_t s_va = v.stack_arg(0);
        uint8_t ch = static_cast<uint8_t>(v.stack_arg(1) & 0xFFu);
        uint32_t res = 0;
        if (const uint8_t* p = v.translate_ptr(s_va, 1)) {
            for (uint32_t i = 0;; ++i) {
                if (p[i] == ch) res = s_va + i;
                if (p[i] == 0) break;
            }
        }
        v.ret_cdecl(res);
    });

    // 0x0057C130: __cdecl int _stricmp(const char* s1, const char* s2)
    vm.hook_guest_address(0x0057C130u, "native_stricmp", [](rf::vm::RfVm& v, uint32_t) {
        uint32_t a_va = v.stack_arg(0);
        uint32_t b_va = v.stack_arg(1);
        int diff = 0;
        const uint8_t* pa = v.translate_ptr(a_va, 1);
        const uint8_t* pb = v.translate_ptr(b_va, 1);
        if (pa && pb) {
            for (size_t i = 0;; ++i) {
                int ca = ascii_tolower(pa[i]);
                int cb = ascii_tolower(pb[i]);
                diff = ca - cb;
                if (diff != 0 || ca == 0) break;
            }
        }
        v.ret_cdecl(static_cast<uint32_t>(diff));
    });

    // 0x00573930: __cdecl const char* strstr(const char* haystack, const char* needle)
    vm.hook_guest_address(0x00573930u, "native_strstr", [](rf::vm::RfVm& v, uint32_t) {
        uint32_t h_va = v.stack_arg(0);
        uint32_t n_va = v.stack_arg(1);
        uint32_t res = 0;
        const char* ph = reinterpret_cast<const char*>(v.translate_ptr(h_va, 1));
        const char* pn = reinterpret_cast<const char*>(v.translate_ptr(n_va, 1));
        if (ph && pn) {
            const char* hit = std::strstr(ph, pn);
            if (hit) res = h_va + static_cast<uint32_t>(hit - ph);
        }
        v.ret_cdecl(res);
    });

    // 0x00539BE0: __cdecl Skeleton* find_or_alloc_skeleton(const char* filename)
    // Replaces an O(800 * strlen) animation lookup loop that dominated level loading!
    vm.hook_guest_address(0x00539BE0u, "native_skeleton_find", [](rf::vm::RfVm& v, uint32_t) {
        uint32_t name_va = v.stack_arg(0);
        const char* name_p = reinterpret_cast<const char*>(v.translate_ptr(name_va, 1));
        if (!name_p) { v.ret_cdecl(0); return; }

        std::string target = strip_ext_lower(name_p);
        constexpr uint32_t kSkelBase = 0x01C459E8u;
        constexpr uint32_t kSkelStride = 0x7Cu;
        constexpr uint32_t kSkelCount = 0x320u;

        uint8_t* table = v.translate_ptr(kSkelBase, kSkelStride * kSkelCount);
        uint32_t first_free = 0;
        for (uint32_t i = 0; i < kSkelCount; ++i) {
            uint32_t eva = kSkelBase + i * kSkelStride;
            const char* ename = table ? reinterpret_cast<const char*>(table + i * kSkelStride) : nullptr;
            if (!ename || ename[0] == 0) {
                if (!first_free) first_free = eva;
            } else {
                if (strip_ext_lower(ename) == target) {
                    v.ret_cdecl(eva);
                    return;
                }
            }
        }
        if (first_free) {
            uint8_t* dst = v.translate_ptr(first_free, kSkelStride);
            if (dst) {
                std::memset(dst + 0x40, 0, 0x3C);
                size_t len = std::strlen(name_p);
                if (len >= 64) len = 63;
                std::memcpy(dst, name_p, len);
                dst[len] = 0;
            }
        }
        v.ret_cdecl(first_free);
    });

    // 0x0057B830 (memmove) & 0x00575840 (memcpy): native ARM64 NEON std::memmove
    auto native_memmove = [](rf::vm::RfVm& v, uint32_t) {
        uint32_t dst_va = v.stack_arg(0);
        uint32_t src_va = v.stack_arg(1);
        uint32_t n = v.stack_arg(2);
        if (n > 0 && dst_va != src_va) {
            uint8_t* dst = v.translate_ptr(dst_va, n);
            const uint8_t* src = v.translate_ptr(src_va, n);
            if (dst && src) std::memmove(dst, src, n);
        }
        v.ret_cdecl(dst_va);
    };
    vm.hook_guest_address(0x0057B830u, "native_memmove", native_memmove);
    vm.hook_guest_address(0x00575840u, "native_memcpy", native_memmove);

    // 0x005829A0: __cdecl int _strnicmp(const char* s1, const char* s2, size_t n)
    vm.hook_guest_address(0x005829A0u, "native_strnicmp", [](rf::vm::RfVm& v, uint32_t) {
        uint32_t a_va = v.stack_arg(0);
        uint32_t b_va = v.stack_arg(1);
        uint32_t n = v.stack_arg(2);
        int diff = 0;
        if (n > 0) {
            const uint8_t* pa = v.translate_ptr(a_va, 1);
            const uint8_t* pb = v.translate_ptr(b_va, 1);
            if (pa && pb) {
                for (uint32_t i = 0; i < n; ++i) {
                    int ca = ascii_tolower(pa[i]);
                    int cb = ascii_tolower(pb[i]);
                    diff = ca - cb;
                    if (diff != 0 || ca == 0) break;
                }
            }
        }
        v.ret_cdecl(static_cast<uint32_t>(diff));
    });

    // 0x00573528: __ftol (handles tail-jumps `jmp __ftol` as well as indirect calls)
    g_aot_dispatch[0x00573528u - kTextBase] = [](CpuCtx& c) {
        c.ftol();
        c.eip = c.pop32();
    };

    vm.logf("Hot native ARM64 replacements registered (CRC32, qsort_swap, strncpy, strchr, strrchr, stricmp, strstr, skel_find, memmove, memcpy, ftol)");
}

} // namespace rf::recomp
