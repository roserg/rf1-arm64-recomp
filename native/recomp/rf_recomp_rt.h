#pragma once

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "vm/rf_vm.h"

namespace rf::recomp {

constexpr uint32_t kTextBase = 0x00401000u;
constexpr uint32_t kTextSpan = 0x00188000u; // covers 0x00401000..0x00589000

struct AotStopException {};

struct CpuCtx;
using RecompFn = void(*)(CpuCtx&);

// Flat O(1) dispatch table for all statically recompiled RF.exe functions
extern RecompFn g_aot_dispatch[kTextSpan];

struct CpuCtx : public rf::vm::FastRegs {
    bool cf = false, zf = false, sf = false, of = false, pf = false, df = false;

    // Full x87 FPU state (live across all native ARM64 AOT calls!)
    double fpu[8] = {};
    uint8_t fempty[8] = {1, 1, 1, 1, 1, 1, 1, 1};
    int ftop = 0;
    uint16_t fsw = 0;
    uint16_t fcw = 0x027Fu;

    // Direct host pointers to the 4 mapped 32-bit guest regions (L1-speed access!)
    uint8_t* img_ptr = nullptr;  // 0x00400000..0x02100000
    uint8_t* stk_ptr = nullptr;  // 0x0F000000..0x0F400000
    uint8_t* heap_ptr = nullptr; // 0x10000000..0x18000000
    uint8_t* sys_ptr = nullptr;  // 0x7EFD0000..0x7EFF0000

    rf::vm::RfVm* vm = nullptr;
    uint64_t aot_calls = 0;
    uint64_t hook_calls = 0;
    uint64_t fallback_calls = 0;

    inline void bind_vm(rf::vm::RfVm& v) {
        vm = &v;
        img_ptr  = v.region_base(rf::vm::RfVm::kImageBase);
        stk_ptr  = v.region_base(rf::vm::RfVm::kStackBase);
        heap_ptr = v.region_base(rf::vm::RfVm::kHeapBase);
        sys_ptr  = v.region_base(rf::vm::RfVm::kSysBase);
    }

    inline uint8_t* fast_ptr(uint32_t a) const {
        if (a - 0x10000000u < 0x08000000u) return heap_ptr + (a - 0x10000000u);
        if (a - 0x0F000000u < 0x00400000u) return stk_ptr  + (a - 0x0F000000u);
        if (a - 0x00400000u < 0x01D00000u) return img_ptr  + (a - 0x00400000u);
        if (a - 0x7EFD0000u < 0x00020000u) return sys_ptr  + (a - 0x7EFD0000u);
        return vm->translate_ptr(a, 1);
    }

    inline uint8_t r8(uint32_t a) const {
        if (const uint8_t* p = fast_ptr(a)) return *p;
        return vm->read_u8(a);
    }
    inline uint16_t r16(uint32_t a) const {
        if (const uint8_t* p = fast_ptr(a)) { uint16_t v; std::memcpy(&v, p, 2); return v; }
        return vm->read_u16(a);
    }
    inline uint32_t r32(uint32_t a) const {
        if (const uint8_t* p = fast_ptr(a)) { uint32_t v; std::memcpy(&v, p, 4); return v; }
        return vm->read_u32(a);
    }
    inline uint64_t r64(uint32_t a) const {
        if (const uint8_t* p = fast_ptr(a)) { uint64_t v; std::memcpy(&v, p, 8); return v; }
        return static_cast<uint64_t>(vm->read_u32(a)) | (static_cast<uint64_t>(vm->read_u32(a + 4u)) << 32);
    }
    inline float rf32(uint32_t a) const {
        uint32_t u = r32(a);
        float f = 0.0f;
        std::memcpy(&f, &u, 4);
        return f;
    }
    inline double rf64(uint32_t a) const {
        uint64_t u = r64(a);
        double d = 0.0;
        std::memcpy(&d, &u, 8);
        return d;
    }
    static inline double floatx80_to_double(const uint8_t raw[10]) {
        uint64_t mant = 0;
        uint16_t exp_sign = 0;
        std::memcpy(&mant, raw, 8);
        std::memcpy(&exp_sign, raw + 8, 2);
        uint64_t sign = (exp_sign & 0x8000u) ? (1ull << 63) : 0ull;
        int exp = static_cast<int>(exp_sign & 0x7FFFu);
        if (exp == 0 && mant == 0) {
            double z = 0.0;
            std::memcpy(&z, &sign, 8);
            return z;
        }
        if (exp == 0x7FFF) {
            uint64_t bits = sign | (0x7FFull << 52) | ((mant & 0x7FFFFFFFFFFFFFFFull) ? 1ull : 0ull);
            double d = 0.0;
            std::memcpy(&d, &bits, 8);
            return d;
        }
        int dexp = exp - 16383 + 1023;
        if (dexp <= 0) return 0.0;
        if (dexp >= 0x7FF) {
            uint64_t bits = sign | (0x7FFull << 52);
            double d = 0.0;
            std::memcpy(&d, &bits, 8);
            return d;
        }
        uint64_t dfrac = (mant >> 11) & 0x000FFFFFFFFFFFFFull;
        uint64_t bits = sign | (static_cast<uint64_t>(dexp) << 52) | dfrac;
        double d = 0.0;
        std::memcpy(&d, &bits, 8);
        return d;
    }
    static inline void double_to_floatx80(double d, uint8_t raw[10]) {
        uint64_t bits = 0;
        std::memcpy(&bits, &d, 8);
        uint16_t sign = (bits >> 63) ? 0x8000u : 0u;
        int dexp = static_cast<int>((bits >> 52) & 0x7FFu);
        uint64_t dfrac = bits & 0x000FFFFFFFFFFFFFull;
        uint64_t mant = 0;
        uint16_t exp_sign = sign;
        if (dexp == 0 && dfrac == 0) {
            mant = 0;
            exp_sign = sign;
        } else if (dexp == 0x7FF) {
            mant = (1ull << 63) | (dfrac << 11);
            exp_sign = sign | 0x7FFFu;
        } else {
            mant = (1ull << 63) | (dfrac << 11);
            exp_sign = sign | static_cast<uint16_t>(dexp - 1023 + 16383);
        }
        std::memcpy(raw, &mant, 8);
        std::memcpy(raw + 8, &exp_sign, 2);
    }
    inline double rf80(uint32_t a) const {
        uint8_t raw[10] = {};
        if (const uint8_t* p = fast_ptr(a)) {
            std::memcpy(raw, p, 10);
        } else {
            for (uint32_t i = 0; i < 10; ++i) raw[i] = vm->read_u8(a + i);
        }
        return floatx80_to_double(raw);
    }
    inline void wf80(uint32_t a, double d) {
        uint8_t raw[10] = {};
        double_to_floatx80(d, raw);
        if (uint8_t* p = fast_ptr(a)) {
            std::memcpy(p, raw, 10);
        } else {
            for (uint32_t i = 0; i < 10; ++i) vm->write_u8(a + i, raw[i]);
        }
    }

    inline void w8(uint32_t a, uint8_t v) {
        if (uint8_t* p = fast_ptr(a)) { *p = v; return; }
        vm->write_u8(a, v);
    }
    inline void w16(uint32_t a, uint16_t v) {
        if (uint8_t* p = fast_ptr(a)) { std::memcpy(p, &v, 2); return; }
        vm->write_u16(a, v);
    }
    inline void w32(uint32_t a, uint32_t v) {
        if (uint8_t* p = fast_ptr(a)) { std::memcpy(p, &v, 4); return; }
        vm->write_u32(a, v);
    }
    inline void w64(uint32_t a, uint64_t v) {
        if (uint8_t* p = fast_ptr(a)) { std::memcpy(p, &v, 8); return; }
        vm->write_u32(a, static_cast<uint32_t>(v));
        vm->write_u32(a + 4u, static_cast<uint32_t>(v >> 32));
    }
    inline void wf32(uint32_t a, float f) {
        uint32_t u = 0; std::memcpy(&u, &f, 4); w32(a, u);
    }
    inline void wf64(uint32_t a, double d) {
        uint64_t u = 0; std::memcpy(&u, &d, 8); w64(a, u);
    }

    inline void push32(uint32_t v) { esp -= 4u; w32(esp, v); }
    inline uint32_t pop32() { uint32_t v = r32(esp); esp += 4u; return v; }
    inline void push16(uint16_t v) { esp -= 2u; w16(esp, v); }
    inline uint16_t pop16() { uint16_t v = r16(esp); esp += 2u; return v; }

    inline void pushad() {
        uint32_t orig_esp = esp;
        push32(eax); push32(ecx); push32(edx); push32(ebx);
        push32(orig_esp); push32(ebp); push32(esi); push32(edi);
    }
    inline void popad() {
        edi = pop32(); esi = pop32(); ebp = pop32(); (void)pop32();
        ebx = pop32(); edx = pop32(); ecx = pop32(); eax = pop32();
    }
    inline uint32_t pack_eflags() const {
        uint32_t ef = 0x202u;
        if (cf) ef |= 0x001u;
        if (pf) ef |= 0x004u;
        if (zf) ef |= 0x040u;
        if (sf) ef |= 0x080u;
        if (df) ef |= 0x400u;
        if (of) ef |= 0x800u;
        return ef;
    }
    inline void unpack_eflags(uint32_t ef) {
        cf = (ef & 0x001u) != 0;
        pf = (ef & 0x004u) != 0;
        zf = (ef & 0x040u) != 0;
        sf = (ef & 0x080u) != 0;
        df = (ef & 0x400u) != 0;
        of = (ef & 0x800u) != 0;
    }

    // --- x87 FPU operations ---
    inline void fpush(double v) {
        ftop = (ftop - 1) & 7;
        fpu[ftop] = v;
        fempty[ftop] = 0;
    }
    inline double fpop() {
        double v = fpu[ftop];
        fempty[ftop] = 1;
        ftop = (ftop + 1) & 7;
        return v;
    }
    inline double& fst(int idx) { return fpu[(ftop + idx) & 7]; }
    inline void ffree_reg(int idx) { fempty[(ftop + idx) & 7] = 1; }
    inline void finit() {
        ftop = 0;
        fsw = 0;
        fcw = 0x037Fu;
        std::memset(fempty, 1, sizeof(fempty));
    }
    inline void fxam() {
        fsw &= ~0x4700u;
        if (fempty[ftop]) {
            fsw |= 0x4100u; // Empty (C3=1, C0=1)
            return;
        }
        double v = fpu[ftop];
        if (std::signbit(v)) fsw |= 0x0200u; // C1 = sign
        if (std::isnan(v)) fsw |= 0x0100u;       // NaN (C0=1)
        else if (std::isinf(v)) fsw |= 0x0500u;  // Inf (C2=1, C0=1)
        else if (v == 0.0) fsw |= 0x4000u;       // Zero (C3=1)
        else fsw |= 0x0400u;                     // Normal (C2=1)
    }
    inline uint16_t get_ftag() const {
        uint16_t tag = 0;
        for (int i = 0; i < 8; ++i) {
            if (fempty[i]) tag |= static_cast<uint16_t>(3u << (i * 2));
        }
        return tag;
    }
    inline void fnstenv(uint32_t a) {
        w32(a + 0x00, static_cast<uint32_t>(fcw));
        w32(a + 0x04, static_cast<uint32_t>(get_fsw()));
        w32(a + 0x08, static_cast<uint32_t>(get_ftag()));
        w32(a + 0x0C, 0u);
        w32(a + 0x10, 0u);
        w32(a + 0x14, 0u);
        w32(a + 0x18, 0u);
    }
    inline void fldenv(uint32_t a) {
        fcw = static_cast<uint16_t>(r32(a + 0x00) & 0xFFFFu);
        fsw = static_cast<uint16_t>(r32(a + 0x04) & 0xFFFFu);
        ftop = (fsw >> 11) & 7;
        uint16_t tag = static_cast<uint16_t>(r32(a + 0x08) & 0xFFFFu);
        for (int i = 0; i < 8; ++i) {
            fempty[i] = (((tag >> (i * 2)) & 3u) == 3u) ? 1u : 0u;
        }
    }
    inline void fnsave(uint32_t a) {
        fnstenv(a);
        for (int i = 0; i < 8; ++i) {
            wf80(a + 28u + static_cast<uint32_t>(i * 10), fpu[(ftop + i) & 7]);
        }
        finit();
    }
    inline void frstor(uint32_t a) {
        fldenv(a);
        for (int i = 0; i < 8; ++i) {
            fpu[(ftop + i) & 7] = rf80(a + 28u + static_cast<uint32_t>(i * 10));
        }
    }
    inline void cpuid() {
        uint32_t leaf = eax;
        if (leaf == 0u) {
            eax = 1u;
            ebx = 0x756E6547u; // "Genu"
            edx = 0x49656E69u; // "ineI"
            ecx = 0x6C65746Eu; // "ntel"
        } else if (leaf == 1u) {
            eax = 0x0000068Au; // Pentium III stepping
            ebx = 0u;
            ecx = 0u;
            edx = 0x0383F9FFu; // FPU + TSC + CMOV + MMX + SSE
        } else if (leaf == 0x80000000u) {
            eax = 0x80000000u;
            ebx = ecx = edx = 0u;
        } else {
            eax = ebx = ecx = edx = 0u;
        }
    }
    inline void fcom(double a, double b) {
        fsw &= ~0x4500u;
        if (std::isnan(a) || std::isnan(b)) {
            fsw |= 0x4500u;
        } else if (a < b) {
            fsw |= 0x0100u;
        } else if (a == b) {
            fsw |= 0x4000u;
        }
    }
    inline void fcomi(double a, double b) {
        of = false; sf = false;
        if (std::isnan(a) || std::isnan(b)) {
            zf = true; pf = true; cf = true;
        } else if (a < b) {
            zf = false; pf = false; cf = true;
        } else if (a == b) {
            zf = true; pf = false; cf = false;
        } else {
            zf = false; pf = false; cf = false;
        }
    }
    inline uint16_t get_fsw() const {
        return static_cast<uint16_t>((fsw & ~0x3800u) | ((ftop & 7) << 11));
    }
    inline void sahf() {
        uint8_t ah = static_cast<uint8_t>((eax >> 8) & 0xFFu);
        cf = (ah & 0x01u) != 0;
        pf = (ah & 0x04u) != 0;
        zf = (ah & 0x40u) != 0;
        sf = (ah & 0x80u) != 0;
    }
    inline void lahf() {
        uint8_t ah = 0x02u | (cf ? 0x01u : 0u) | (pf ? 0x04u : 0u) | (zf ? 0x40u : 0u) | (sf ? 0x80u : 0u);
        eax = (eax & 0xFFFF00FFu) | (static_cast<uint32_t>(ah) << 8);
    }
    inline void rdtsc() {
        uint64_t cnt = 0;
#if defined(__aarch64__)
        asm volatile("mrs %0, cntvct_el0" : "=r"(cnt));
        cnt *= 64ull; // scale ~19.2-24 MHz ARM counter to ~1.5 GHz x86 TSC range
#else
        static uint64_t fallback_tsc = 0;
        cnt = (fallback_tsc += 1000ull);
#endif
        eax = static_cast<uint32_t>(cnt & 0xFFFFFFFFull);
        edx = static_cast<uint32_t>(cnt >> 32);
    }
    inline void ftol() {
        double d = fpop();
        int64_t v = static_cast<int64_t>(d);
        eax = static_cast<uint32_t>(v);
        edx = static_cast<uint32_t>(static_cast<uint64_t>(v) >> 32);
    }
    inline int64_t frnd_int(double d) const {
        int rc = (fcw >> 10) & 3;
        switch (rc) {
            case 1: return static_cast<int64_t>(std::floor(d)); // round down
            case 2: return static_cast<int64_t>(std::ceil(d));  // round up
            case 3: return static_cast<int64_t>(std::trunc(d)); // truncate
            default: return static_cast<int64_t>(std::nearbyint(d)); // nearest
        }
    }

    // --- Integer flags & ALU ---
    static inline bool parity8(uint8_t v) {
        v ^= v >> 4; v ^= v >> 2; v ^= v >> 1;
        return (v & 1u) == 0;
    }
    inline void set_zsp32(uint32_t r) { zf = (r == 0); sf = (r & 0x80000000u) != 0; pf = parity8(static_cast<uint8_t>(r)); }
    inline void set_zsp16(uint16_t r) { zf = (r == 0); sf = (r & 0x8000u) != 0; pf = parity8(static_cast<uint8_t>(r)); }
    inline void set_zsp8(uint8_t r)   { zf = (r == 0); sf = (r & 0x80u) != 0; pf = parity8(r); }

    inline uint32_t add32(uint32_t a, uint32_t b) {
        uint64_t r64 = static_cast<uint64_t>(a) + b;
        uint32_t r = static_cast<uint32_t>(r64);
        cf = (r64 >> 32) != 0; of = (((a ^ r) & (b ^ r)) & 0x80000000u) != 0; set_zsp32(r); return r;
    }
    inline uint32_t adc32(uint32_t a, uint32_t b) {
        uint64_t r64 = static_cast<uint64_t>(a) + b + (cf ? 1ull : 0ull);
        uint32_t r = static_cast<uint32_t>(r64);
        cf = (r64 >> 32) != 0; of = (((a ^ r) & (b ^ r)) & 0x80000000u) != 0; set_zsp32(r); return r;
    }
    inline uint16_t add16(uint16_t a, uint16_t b) {
        uint32_t rv = static_cast<uint32_t>(a) + b;
        uint16_t r = static_cast<uint16_t>(rv);
        cf = (rv >> 16) != 0; of = (((a ^ r) & (b ^ r)) & 0x8000u) != 0; set_zsp16(r); return r;
    }
    inline uint16_t adc16(uint16_t a, uint16_t b) {
        uint32_t rv = static_cast<uint32_t>(a) + b + (cf ? 1u : 0u);
        uint16_t r = static_cast<uint16_t>(rv);
        cf = (rv >> 16) != 0; of = (((a ^ r) & (b ^ r)) & 0x8000u) != 0; set_zsp16(r); return r;
    }
    inline uint8_t add8(uint8_t a, uint8_t b) {
        uint16_t rv = static_cast<uint16_t>(a) + b;
        uint8_t r = static_cast<uint8_t>(rv);
        cf = (rv >> 8) != 0; of = (((a ^ r) & (b ^ r)) & 0x80u) != 0; set_zsp8(r); return r;
    }
    inline uint8_t adc8(uint8_t a, uint8_t b) {
        uint16_t rv = static_cast<uint16_t>(a) + b + (cf ? 1u : 0u);
        uint8_t r = static_cast<uint8_t>(rv);
        cf = (rv >> 8) != 0; of = (((a ^ r) & (b ^ r)) & 0x80u) != 0; set_zsp8(r); return r;
    }

    inline uint32_t sub32(uint32_t a, uint32_t b) {
        uint32_t r = a - b; cf = a < b; of = (((a ^ b) & (a ^ r)) & 0x80000000u) != 0; set_zsp32(r); return r;
    }
    inline uint32_t sbb32(uint32_t a, uint32_t b) {
        uint64_t sub = static_cast<uint64_t>(b) + (cf ? 1ull : 0ull);
        uint32_t r = static_cast<uint32_t>(static_cast<uint64_t>(a) - sub);
        cf = static_cast<uint64_t>(a) < sub; of = (((a ^ b) & (a ^ r)) & 0x80000000u) != 0; set_zsp32(r); return r;
    }
    inline uint16_t sub16(uint16_t a, uint16_t b) {
        uint16_t r = static_cast<uint16_t>(a - b); cf = a < b; of = (((a ^ b) & (a ^ r)) & 0x8000u) != 0; set_zsp16(r); return r;
    }
    inline uint16_t sbb16(uint16_t a, uint16_t b) {
        uint32_t sub = static_cast<uint32_t>(b) + (cf ? 1u : 0u);
        uint16_t r = static_cast<uint16_t>(static_cast<uint32_t>(a) - sub);
        cf = static_cast<uint32_t>(a) < sub; of = (((a ^ b) & (a ^ r)) & 0x8000u) != 0; set_zsp16(r); return r;
    }
    inline uint8_t sub8(uint8_t a, uint8_t b) {
        uint8_t r = static_cast<uint8_t>(a - b); cf = a < b; of = (((a ^ b) & (a ^ r)) & 0x80u) != 0; set_zsp8(r); return r;
    }
    inline uint8_t sbb8(uint8_t a, uint8_t b) {
        uint16_t sub = static_cast<uint16_t>(b) + (cf ? 1u : 0u);
        uint8_t r = static_cast<uint8_t>(static_cast<uint16_t>(a) - sub);
        cf = static_cast<uint16_t>(a) < sub; of = (((a ^ b) & (a ^ r)) & 0x80u) != 0; set_zsp8(r); return r;
    }

    inline uint32_t inc32(uint32_t a) { uint32_t r = a + 1; of = (a == 0x7FFFFFFFu); set_zsp32(r); return r; }
    inline uint32_t dec32(uint32_t a) { uint32_t r = a - 1; of = (a == 0x80000000u); set_zsp32(r); return r; }
    inline uint16_t inc16(uint16_t a) { uint16_t r = static_cast<uint16_t>(a + 1); of = (a == 0x7FFFu); set_zsp16(r); return r; }
    inline uint16_t dec16(uint16_t a) { uint16_t r = static_cast<uint16_t>(a - 1); of = (a == 0x8000u); set_zsp16(r); return r; }
    inline uint8_t  inc8(uint8_t a)   { uint8_t r = static_cast<uint8_t>(a + 1); of = (a == 0x7Fu); set_zsp8(r); return r; }
    inline uint8_t  dec8(uint8_t a)   { uint8_t r = static_cast<uint8_t>(a - 1); of = (a == 0x80u); set_zsp8(r); return r; }

    inline uint32_t logic32(uint32_t r) { cf = false; of = false; set_zsp32(r); return r; }
    inline uint16_t logic16(uint16_t r) { cf = false; of = false; set_zsp16(r); return r; }
    inline uint8_t  logic8(uint8_t r)   { cf = false; of = false; set_zsp8(r);  return r; }

    inline uint32_t shl32(uint32_t a, uint32_t c) {
        c &= 31u; if (c == 0) return a;
        uint32_t r = a << c; cf = ((a >> (32u - c)) & 1u) != 0;
        if (c == 1) of = (((r >> 31) & 1u) ^ (cf ? 1u : 0u)) != 0;
        set_zsp32(r); return r;
    }
    inline uint32_t shr32(uint32_t a, uint32_t c) {
        c &= 31u; if (c == 0) return a;
        uint32_t r = a >> c; cf = ((a >> (c - 1u)) & 1u) != 0;
        if (c == 1) of = (a & 0x80000000u) != 0;
        set_zsp32(r); return r;
    }
    inline uint32_t sar32(uint32_t a, uint32_t c) {
        c &= 31u; if (c == 0) return a;
        int32_t sa = static_cast<int32_t>(a); uint32_t r = static_cast<uint32_t>(sa >> c);
        cf = ((sa >> (c - 1u)) & 1) != 0; if (c == 1) of = false;
        set_zsp32(r); return r;
    }
    inline uint32_t rol32(uint32_t a, uint32_t c) {
        c &= 31u; if (c == 0) return a;
        uint32_t r = (a << c) | (a >> (32u - c)); cf = (r & 1u) != 0;
        if (c == 1) of = (((r >> 31) ^ (r & 1u)) != 0);
        return r;
    }
    inline uint32_t ror32(uint32_t a, uint32_t c) {
        c &= 31u; if (c == 0) return a;
        uint32_t r = (a >> c) | (a << (32u - c)); cf = (r & 0x80000000u) != 0;
        if (c == 1) of = ((((r >> 31) ^ (r >> 30)) & 1u) != 0);
        return r;
    }
    inline uint32_t shld32(uint32_t dst, uint32_t src, uint32_t c) {
        c &= 31u; if (c == 0) return dst;
        uint32_t r = (dst << c) | (src >> (32u - c));
        cf = ((dst >> (32u - c)) & 1u) != 0;
        set_zsp32(r); return r;
    }
    inline uint32_t shrd32(uint32_t dst, uint32_t src, uint32_t c) {
        c &= 31u; if (c == 0) return dst;
        uint32_t r = (dst >> c) | (src << (32u - c));
        cf = ((dst >> (c - 1u)) & 1u) != 0;
        set_zsp32(r); return r;
    }
    inline uint16_t shl16(uint16_t a, uint32_t c) {
        c &= 31u; if (c == 0) return a;
        uint16_t r = static_cast<uint16_t>(a << c);
        cf = (c <= 16) ? (((a >> (16 - c)) & 1u) != 0) : false;
        set_zsp16(r); return r;
    }
    inline uint16_t shr16(uint16_t a, uint32_t c) {
        c &= 31u; if (c == 0) return a;
        uint16_t r = static_cast<uint16_t>(a >> c);
        cf = (c <= 16) ? (((a >> (c - 1u)) & 1u) != 0) : false;
        set_zsp16(r); return r;
    }
    inline uint16_t sar16(uint16_t a, uint32_t c) {
        c &= 31u; if (c == 0) return a;
        int16_t sa = static_cast<int16_t>(a);
        uint16_t r = static_cast<uint16_t>(sa >> (c > 15 ? 15 : c));
        cf = (sa < 0) && (c >= 16) ? true : (((sa >> (c - 1u)) & 1) != 0);
        set_zsp16(r); return r;
    }
    inline uint8_t shl8(uint8_t a, uint32_t c) {
        c &= 31u; if (c == 0) return a;
        uint8_t r = static_cast<uint8_t>(a << c);
        cf = (c <= 8) ? (((a >> (8 - c)) & 1u) != 0) : false;
        set_zsp8(r); return r;
    }
    inline uint8_t shr8(uint8_t a, uint32_t c) {
        c &= 31u; if (c == 0) return a;
        uint8_t r = static_cast<uint8_t>(a >> c);
        cf = (c <= 8) ? (((a >> (c - 1u)) & 1u) != 0) : false;
        set_zsp8(r); return r;
    }
    inline uint8_t sar8(uint8_t a, uint32_t c) {
        c &= 31u; if (c == 0) return a;
        int8_t sa = static_cast<int8_t>(a);
        uint8_t r = static_cast<uint8_t>(sa >> (c > 7 ? 7 : c));
        cf = (sa < 0) && (c >= 8) ? true : (((sa >> (c - 1u)) & 1) != 0);
        set_zsp8(r); return r;
    }
    inline uint8_t rol8(uint8_t a, uint32_t c) {
        c &= 7u; if (c == 0) return a;
        uint8_t r = static_cast<uint8_t>((a << c) | (a >> (8u - c))); cf = (r & 1u) != 0; return r;
    }
    inline uint8_t ror8(uint8_t a, uint32_t c) {
        c &= 7u; if (c == 0) return a;
        uint8_t r = static_cast<uint8_t>((a >> c) | (a << (8u - c))); cf = (r & 0x80u) != 0; return r;
    }
    inline uint32_t rcl32(uint32_t a, uint32_t c) {
        c %= 33u; if (c == 0) return a;
        uint32_t cur = a; bool carry = cf;
        for (uint32_t i = 0; i < c; ++i) {
            bool ncf = (cur & 0x80000000u) != 0;
            cur = (cur << 1) | (carry ? 1u : 0u);
            carry = ncf;
        }
        cf = carry;
        if (c == 1) of = (((cur >> 31) ^ (cf ? 1u : 0u)) != 0);
        return cur;
    }
    inline uint32_t rcr32(uint32_t a, uint32_t c) {
        c %= 33u; if (c == 0) return a;
        uint32_t cur = a; bool carry = cf;
        for (uint32_t i = 0; i < c; ++i) {
            bool ncf = (cur & 1u) != 0;
            cur = (cur >> 1) | (carry ? 0x80000000u : 0u);
            carry = ncf;
        }
        cf = carry;
        if (c == 1) of = ((((cur >> 31) ^ (cur >> 30)) & 1u) != 0);
        return cur;
    }
    inline uint16_t rcl16(uint16_t a, uint32_t c) {
        c %= 17u; if (c == 0) return a;
        uint16_t cur = a; bool carry = cf;
        for (uint32_t i = 0; i < c; ++i) {
            bool ncf = (cur & 0x8000u) != 0;
            cur = static_cast<uint16_t>((cur << 1) | (carry ? 1u : 0u));
            carry = ncf;
        }
        cf = carry;
        return cur;
    }
    inline uint16_t rcr16(uint16_t a, uint32_t c) {
        c %= 17u; if (c == 0) return a;
        uint16_t cur = a; bool carry = cf;
        for (uint32_t i = 0; i < c; ++i) {
            bool ncf = (cur & 1u) != 0;
            cur = static_cast<uint16_t>((cur >> 1) | (carry ? 0x8000u : 0u));
            carry = ncf;
        }
        cf = carry;
        return cur;
    }
    inline uint8_t rcl8(uint8_t a, uint32_t c) {
        c %= 9u; if (c == 0) return a;
        uint8_t cur = a; bool carry = cf;
        for (uint32_t i = 0; i < c; ++i) {
            bool ncf = (cur & 0x80u) != 0;
            cur = static_cast<uint8_t>((cur << 1) | (carry ? 1u : 0u));
            carry = ncf;
        }
        cf = carry;
        return cur;
    }
    inline uint8_t rcr8(uint8_t a, uint32_t c) {
        c %= 9u; if (c == 0) return a;
        uint8_t cur = a; bool carry = cf;
        for (uint32_t i = 0; i < c; ++i) {
            bool ncf = (cur & 1u) != 0;
            cur = static_cast<uint8_t>((cur >> 1) | (carry ? 0x80u : 0u));
            carry = ncf;
        }
        cf = carry;
        return cur;
    }

    inline void mul32(uint32_t b) {
        uint64_t r = static_cast<uint64_t>(eax) * b;
        eax = static_cast<uint32_t>(r); edx = static_cast<uint32_t>(r >> 32); cf = of = (edx != 0);
    }
    inline void imul1_32(uint32_t b) {
        int64_t r = static_cast<int64_t>(static_cast<int32_t>(eax)) * static_cast<int32_t>(b);
        eax = static_cast<uint32_t>(r); edx = static_cast<uint32_t>(static_cast<uint64_t>(r) >> 32);
        cf = of = (r != static_cast<int64_t>(static_cast<int32_t>(eax)));
    }
    inline void div32(uint32_t b) {
        if (b == 0) return;
        uint64_t num = (static_cast<uint64_t>(edx) << 32) | eax;
        eax = static_cast<uint32_t>(num / b); edx = static_cast<uint32_t>(num % b);
    }
    inline void idiv32(uint32_t b) {
        int32_t sb = static_cast<int32_t>(b); if (sb == 0) return;
        int64_t num = (static_cast<int64_t>(static_cast<int32_t>(edx)) << 32) | eax;
        eax = static_cast<uint32_t>(num / sb); edx = static_cast<uint32_t>(num % sb);
    }
    inline void mul16(uint16_t b) {
        uint32_t r = static_cast<uint32_t>(eax & 0xFFFFu) * b;
        eax = (eax & 0xFFFF0000u) | (r & 0xFFFFu);
        edx = (edx & 0xFFFF0000u) | ((r >> 16) & 0xFFFFu);
        cf = of = ((r >> 16) != 0);
    }
    inline void mul8(uint8_t b) {
        uint16_t r = static_cast<uint16_t>(eax & 0xFFu) * b;
        eax = (eax & 0xFFFF0000u) | r;
        cf = of = ((r >> 8) != 0);
    }

    inline uint32_t bsf32(uint32_t v) {
        if (v == 0) { zf = true; return 0; }
        zf = false; return static_cast<uint32_t>(__builtin_ctz(v));
    }
    inline uint32_t bsr32(uint32_t v) {
        if (v == 0) { zf = true; return 0; }
        zf = false; return static_cast<uint32_t>(31 - __builtin_clz(v));
    }

    // --- String instructions ---
    inline void movsd_1() { uint32_t s = df ? static_cast<uint32_t>(-4) : 4u; w32(edi, r32(esi)); esi += s; edi += s; }
    inline void movsw_1() { uint32_t s = df ? static_cast<uint32_t>(-2) : 2u; w16(edi, r16(esi)); esi += s; edi += s; }
    inline void movsb_1() { uint32_t s = df ? static_cast<uint32_t>(-1) : 1u; w8(edi, r8(esi)); esi += s; edi += s; }
    inline void stosd_1() { uint32_t s = df ? static_cast<uint32_t>(-4) : 4u; w32(edi, eax); edi += s; }
    inline void stosw_1() { uint32_t s = df ? static_cast<uint32_t>(-2) : 2u; w16(edi, static_cast<uint16_t>(eax)); edi += s; }
    inline void stosb_1() { uint32_t s = df ? static_cast<uint32_t>(-1) : 1u; w8(edi, static_cast<uint8_t>(eax)); edi += s; }

    inline void rep_movsd() {
        if (!df && ecx > 0) {
            uint8_t* dst = fast_ptr(edi);
            const uint8_t* src = fast_ptr(esi);
            if (dst && src) { std::memmove(dst, src, ecx * 4u); esi += ecx * 4u; edi += ecx * 4u; ecx = 0; return; }
        }
        while (ecx > 0) { movsd_1(); ecx--; }
    }
    inline void rep_movsw() {
        if (!df && ecx > 0) {
            uint8_t* dst = fast_ptr(edi);
            const uint8_t* src = fast_ptr(esi);
            if (dst && src) { std::memmove(dst, src, ecx * 2u); esi += ecx * 2u; edi += ecx * 2u; ecx = 0; return; }
        }
        while (ecx > 0) { movsw_1(); ecx--; }
    }
    inline void rep_movsb() {
        if (!df && ecx > 0) {
            uint8_t* dst = fast_ptr(edi);
            const uint8_t* src = fast_ptr(esi);
            if (dst && src) { std::memmove(dst, src, ecx); esi += ecx; edi += ecx; ecx = 0; return; }
        }
        while (ecx > 0) { movsb_1(); ecx--; }
    }
    inline void rep_stosd() {
        if (!df && ecx > 0) {
            if (uint8_t* dst = fast_ptr(edi)) {
                if (eax == 0) { std::memset(dst, 0, ecx * 4u); }
                else { uint32_t* p = reinterpret_cast<uint32_t*>(dst); for (uint32_t i = 0; i < ecx; ++i) p[i] = eax; }
                edi += ecx * 4u; ecx = 0; return;
            }
        }
        while (ecx > 0) { stosd_1(); ecx--; }
    }
    inline void rep_stosw() { while (ecx > 0) { stosw_1(); ecx--; } }
    inline void rep_stosb() {
        if (!df && ecx > 0) {
            if (uint8_t* dst = fast_ptr(edi)) { std::memset(dst, eax & 0xFFu, ecx); edi += ecx; ecx = 0; return; }
        }
        while (ecx > 0) { stosb_1(); ecx--; }
    }
    inline void repne_scasb() {
        uint8_t al = static_cast<uint8_t>(eax & 0xFFu);
        uint32_t s = df ? static_cast<uint32_t>(-1) : 1u;
        while (ecx > 0) {
            uint8_t b = r8(edi);
            (void)sub8(al, b);
            edi += s; ecx--;
            if (zf) break;
        }
    }
    inline void repe_cmpsb() {
        uint32_t s = df ? static_cast<uint32_t>(-1) : 1u;
        while (ecx > 0) {
            uint8_t a = r8(esi);
            uint8_t b = r8(edi);
            (void)sub8(a, b);
            esi += s; edi += s; ecx--;
            if (!zf) break;
        }
    }

    // --- Pure native AOT / hook call dispatch (zero-Unicorn) ---
    void on_unmapped_call(uint32_t target_va);

    inline void call_va(uint32_t target_va) {
        if (vm->stopped()) throw AotStopException{};
        // 1. Direct O(1) AOT table lookup
        if (target_va - kTextBase < kTextSpan) {
            if (RecompFn f = g_aot_dispatch[target_va - kTextBase]) {
                aot_calls++;
                f(*this);
                return;
            }
        }
        // 2. Direct Win32 IAT thunk or native engine hook (GLES3, Input, HotNative, Audio)
        if (target_va - rf::vm::RfVm::kThunkBase < rf::vm::RfVm::kThunkSize) {
            hook_calls++;
            vm->invoke_thunk_direct(target_va);
            if (vm->stopped()) throw AotStopException{};
            return;
        }
        if (uint32_t thunk_va = vm->find_patched_hook(target_va)) {
            hook_calls++;
            vm->invoke_thunk_direct(thunk_va);
            if (vm->stopped()) throw AotStopException{};
            return;
        }
        // 3. Unmapped target diagnostic
        fallback_calls++;
        on_unmapped_call(target_va);
        if (vm->stopped()) throw AotStopException{};
    }

    void load_from_vm(rf::vm::RfVm& v);
    void store_to_vm(rf::vm::RfVm& v) const;
};

// Depth-0 pure native ARM64 AOT driver loop (runs RF.exe from CRT entry -> WinMain -> exit!)
bool run_aot_from_winmain(rf::vm::RfVm& vm, std::atomic<bool>& running);

void register_aot_recompiled_functions(rf::vm::RfVm& vm);
void register_hot_native_functions(rf::vm::RfVm& vm);

} // namespace rf::recomp
