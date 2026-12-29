#include "rf_vm.h"

#include <algorithm>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/mman.h>

namespace rf::vm {

namespace {

uint16_t rd16_raw(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t rd32_raw(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

std::string to_lower_ascii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

} // namespace

RfVm::RfVm() = default;

RfVm::~RfVm() {
    shutdown();
}

void RfVm::logf(const char* fmt, ...) const {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (logger_) {
        logger_(buf);
    } else {
        std::fprintf(stderr, "[RFVM] %s\n", buf);
    }
}

bool RfVm::map_region(uint32_t base, uint32_t size) {
    void* ptr = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ptr == MAP_FAILED) {
        logf("mmap failed for 0x%08X size 0x%X", base, size);
        return false;
    }
    regions_.push_back({ base, size, static_cast<uint8_t*>(ptr) });
    return true;
}

bool RfVm::init(const std::string& game_dir) {
    shutdown();
    game_dir_ = game_dir;
    stop_requested_ = false;
    exit_code_ = 0;
    thunk_calls_ = 0;
    next_thunk_va_ = kThunkBase;
    heap_cursor_ = kHeapBase + 0x1000;
    heap_blocks_.clear();
    imports_.clear();
    thunk_to_import_.clear();
    thunk_handlers_.clear();
    thunk_labels_.clear();
    patched_hooks_.clear();
    regs_ = FastRegs{};
    active_regs_ = nullptr;

    if (!map_region(kImageBase, kImageMaxSize) ||
        !map_region(kStackBase, kStackSize) ||
        !map_region(kHeapBase, kHeapSize) ||
        !map_region(kSysBase, kSysSize) ||
        !map_region(kThunkBase, kThunkSize)) {
        shutdown();
        return false;
    }

    setup_teb();
    return true;
}

void RfVm::setup_teb() {
    // Populate minimal Windows TEB & PEB
    write_u32(kTebBase + 0x00, 0xFFFFFFFFu);             // SEH chain end
    write_u32(kTebBase + 0x04, kStackBase + kStackSize); // StackBase
    write_u32(kTebBase + 0x08, kStackBase);              // StackLimit
    write_u32(kTebBase + 0x18, kTebBase);                // Self pointer
    write_u32(kTebBase + 0x20, 0x1000u);                 // ProcessId
    write_u32(kTebBase + 0x24, 0x1004u);                 // ThreadId
    write_u32(kTebBase + 0x30, kPebBase);                // PEB pointer

    write_u32(kPebBase + 0x08, kImageBase);              // ImageBaseAddress
    write_u32(kPebBase + 0x18, 0x10000000u);             // ProcessHeap

    // Initialize stack & return sentinel
    set_reg32(X86_REG_ESP, kStackInitEsp);
    set_reg32(X86_REG_EBP, kStackInitEsp);
    uint32_t sentinel = register_thunk("__rf_exit_sentinel__", [](RfVm& vm, uint32_t) {
        vm.logf("RF.exe returned to entry sentinel (EAX=0x%08X)", vm.reg32(X86_REG_EAX));
        vm.request_stop(static_cast<int>(vm.reg32(X86_REG_EAX)));
    });
    write_u32(kStackInitEsp, sentinel);
}

void RfVm::shutdown() {
    for (auto& r : regions_) {
        if (r.host) {
            munmap(r.host, r.size);
        }
    }
    regions_.clear();
}

bool RfVm::load_rf_exe(const std::string& exe_path) {
    FILE* f = std::fopen(exe_path.c_str(), "rb");
    if (!f) {
        logf("Cannot open PE: %s", exe_path.c_str());
        return false;
    }
    std::fseek(f, 0, SEEK_END);
    long sz = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    std::vector<uint8_t> buf(static_cast<size_t>(sz));
    if (std::fread(buf.data(), 1, buf.size(), f) != buf.size()) {
        std::fclose(f);
        logf("Failed reading PE: %s", exe_path.c_str());
        return false;
    }
    std::fclose(f);

    if (buf.size() < 0x200 || buf[0] != 'M' || buf[1] != 'Z') {
        logf("Invalid MZ header");
        return false;
    }
    uint32_t pe_off = rd32_raw(buf.data() + 0x3C);
    if (std::memcmp(buf.data() + pe_off, "PE\0\0", 4) != 0) {
        logf("Invalid PE signature");
        return false;
    }
    uint16_t num_secs = rd16_raw(buf.data() + pe_off + 6);
    uint16_t opt_size = rd16_raw(buf.data() + pe_off + 20);
    size_t opt_off = pe_off + 24;
    uint32_t ep_rva = rd32_raw(buf.data() + opt_off + 16);
    uint32_t img_base = rd32_raw(buf.data() + opt_off + 28);
    uint32_t size_of_headers = rd32_raw(buf.data() + opt_off + 60);
    uint32_t import_rva = rd32_raw(buf.data() + opt_off + 96 + 8);

    if (img_base != kImageBase) {
        logf("Unexpected ImageBase 0x%08X (expected 0x%08X)", img_base, kImageBase);
        return false;
    }
    image_base_ = img_base;
    entry_point_ = img_base + ep_rva;

    uint8_t* dst_base = translate_ptr(kImageBase, kImageMaxSize);
    if (!dst_base) return false;
    std::memset(dst_base, 0, kImageMaxSize);

    size_t hdr_copy = std::min<size_t>(size_of_headers, buf.size());
    std::memcpy(dst_base, buf.data(), hdr_copy);

    size_t sec_off = opt_off + opt_size;
    for (uint16_t i = 0; i < num_secs; ++i) {
        size_t o = sec_off + static_cast<size_t>(i) * 40;
        uint32_t va = rd32_raw(buf.data() + o + 12);
        uint32_t raw_size = rd32_raw(buf.data() + o + 16);
        uint32_t raw_off = rd32_raw(buf.data() + o + 20);
        if (raw_size > 0 && raw_off + raw_size <= buf.size() && va + raw_size <= kImageMaxSize) {
            std::memcpy(dst_base + va, buf.data() + raw_off, raw_size);
        }
    }

    // Resolve and patch IAT
    if (import_rva != 0) {
        uint32_t desc_va = image_base_ + import_rva;
        while (true) {
            uint32_t orig_thunk = read_u32(desc_va + 0);
            uint32_t name_rva = read_u32(desc_va + 12);
            uint32_t first_thunk = read_u32(desc_va + 16);
            if (orig_thunk == 0 && name_rva == 0 && first_thunk == 0) break;

            std::string dll_name = read_cstr(image_base_ + name_rva);
            uint32_t lookup_va = image_base_ + (orig_thunk ? orig_thunk : first_thunk);
            uint32_t iat_va = image_base_ + first_thunk;

            while (true) {
                uint32_t entry = read_u32(lookup_va);
                if (entry == 0) break;

                ImportEntry imp;
                imp.iat_va = iat_va;
                imp.dll = to_lower_ascii(dll_name);
                if ((entry & 0x80000000u) != 0) {
                    imp.by_ordinal = true;
                    imp.ordinal = static_cast<uint16_t>(entry & 0xFFFFu);
                    imp.name = "#" + std::to_string(imp.ordinal);
                } else {
                    imp.by_ordinal = false;
                    imp.name = read_cstr(image_base_ + entry + 2);
                }

                std::string label = imp.dll + "!" + imp.name;
                imp.thunk_va = register_thunk(label, nullptr);
                write_u32(iat_va, imp.thunk_va);

                size_t idx = imports_.size();
                imports_.push_back(imp);
                thunk_to_import_[imp.thunk_va] = idx;

                lookup_va += 4;
                iat_va += 4;
            }
            desc_va += 20;
        }
    }

    set_reg32(X86_REG_EIP, entry_point_);
    logf("Loaded RF.exe (Pure AOT, zero-Unicorn): Base=0x%08X Entry=0x%08X Imports=%zu",
         image_base_, entry_point_, imports_.size());
    return true;
}

void RfVm::set_default_thunk_handler(ThunkHandler handler) {
    default_thunk_handler_ = std::move(handler);
}

uint32_t RfVm::register_thunk(const std::string& label, ThunkHandler handler) {
    uint32_t va = next_thunk_va_;
    next_thunk_va_ += 4;
    thunk_labels_[va] = label;
    if (handler) {
        thunk_handlers_[va] = std::move(handler);
    }
    return va;
}

bool RfVm::register_import_handler(const std::string& dll_lower, const std::string& name, ThunkHandler handler) {
    std::string dl = to_lower_ascii(dll_lower);
    bool matched = false;
    for (const auto& imp : imports_) {
        if (imp.dll == dl && imp.name == name) {
            thunk_handlers_[imp.thunk_va] = handler;
            matched = true;
        }
    }
    return matched;
}

bool RfVm::hook_guest_address(uint32_t guest_va, const std::string& label, ThunkHandler handler, bool /*patch_jmp*/) {
    uint32_t thunk_va = register_thunk(label, std::move(handler));
    patched_hooks_[guest_va] = thunk_va;
    return true;
}

uint32_t RfVm::find_patched_hook(uint32_t guest_va) const {
    auto it = patched_hooks_.find(guest_va);
    return (it != patched_hooks_.end()) ? it->second : 0u;
}

bool RfVm::invoke_thunk_direct(uint32_t thunk_va) {
    thunk_calls_++;
    auto it = thunk_handlers_.find(thunk_va);
    if (it != thunk_handlers_.end() && it->second) {
        it->second(*this, thunk_va);
        return true;
    }
    if (default_thunk_handler_) {
        default_thunk_handler_(*this, thunk_va);
        return true;
    }
    logf("Unhandled direct thunk at 0x%08X (%s) caller=0x%08X",
         thunk_va, thunk_label(thunk_va).c_str(), return_addr());
    request_stop(-1);
    return false;
}

void RfVm::request_stop(int exit_code) {
    stop_requested_ = true;
    exit_code_ = exit_code;
}

uint32_t RfVm::reg32(int reg) const {
    const FastRegs* r = active_regs_ ? active_regs_ : &regs_;
    switch (reg) {
        case X86_REG_EAX:    return r->eax;
        case X86_REG_ECX:    return r->ecx;
        case X86_REG_EDX:    return r->edx;
        case X86_REG_EBX:    return r->ebx;
        case X86_REG_ESP:    return r->esp;
        case X86_REG_EBP:    return r->ebp;
        case X86_REG_ESI:    return r->esi;
        case X86_REG_EDI:    return r->edi;
        case X86_REG_EIP:    return r->eip;
        case X86_REG_EFLAGS: return r->eflags;
        default:             return 0;
    }
}

void RfVm::set_reg32(int reg, uint32_t val) {
    FastRegs* r = active_regs_ ? active_regs_ : &regs_;
    switch (reg) {
        case X86_REG_EAX:    r->eax = val; return;
        case X86_REG_ECX:    r->ecx = val; return;
        case X86_REG_EDX:    r->edx = val; return;
        case X86_REG_EBX:    r->ebx = val; return;
        case X86_REG_ESP:    r->esp = val; return;
        case X86_REG_EBP:    r->ebp = val; return;
        case X86_REG_ESI:    r->esi = val; return;
        case X86_REG_EDI:    r->edi = val; return;
        case X86_REG_EIP:    r->eip = val; return;
        case X86_REG_EFLAGS: r->eflags = val; return;
        default:             return;
    }
}

uint8_t* RfVm::region_base(uint32_t base_va) const {
    for (const auto& r : regions_) {
        if (r.base == base_va) return r.host;
    }
    return nullptr;
}

uint8_t* RfVm::translate_ptr(uint32_t guest_va, uint32_t min_bytes) const {
    for (const auto& r : regions_) {
        if (guest_va >= r.base && guest_va < r.base + r.size) {
            uint32_t off = guest_va - r.base;
            if (off + min_bytes <= r.size) {
                return r.host + off;
            }
        }
    }
    return nullptr;
}

uint32_t RfVm::read_u32(uint32_t guest_va) const {
    if (const uint8_t* p = translate_ptr(guest_va, 4)) {
        return rd32_raw(p);
    }
    return 0;
}

uint16_t RfVm::read_u16(uint32_t guest_va) const {
    if (const uint8_t* p = translate_ptr(guest_va, 2)) {
        return rd16_raw(p);
    }
    return 0;
}

uint8_t RfVm::read_u8(uint32_t guest_va) const {
    if (const uint8_t* p = translate_ptr(guest_va, 1)) {
        return *p;
    }
    return 0;
}

void RfVm::write_u32(uint32_t guest_va, uint32_t val) {
    if (uint8_t* p = translate_ptr(guest_va, 4)) {
        std::memcpy(p, &val, 4);
    }
}

void RfVm::write_u16(uint32_t guest_va, uint16_t val) {
    if (uint8_t* p = translate_ptr(guest_va, 2)) {
        std::memcpy(p, &val, 2);
    }
}

void RfVm::write_u8(uint32_t guest_va, uint8_t val) {
    if (uint8_t* p = translate_ptr(guest_va, 1)) {
        *p = val;
    }
}

uint32_t RfVm::stack_arg(uint32_t index) const {
    uint32_t esp = reg32(X86_REG_ESP);
    return read_u32(esp + 4u + index * 4u);
}

uint32_t RfVm::return_addr() const {
    uint32_t esp = reg32(X86_REG_ESP);
    return read_u32(esp);
}

void RfVm::ret_stdcall(uint32_t eax_val, uint32_t arg_count) {
    uint32_t esp = reg32(X86_REG_ESP);
    uint32_t ret = read_u32(esp);
    set_reg32(X86_REG_EAX, eax_val);
    set_reg32(X86_REG_ESP, esp + 4u + arg_count * 4u);
    set_reg32(X86_REG_EIP, ret);
}

void RfVm::ret_cdecl(uint32_t eax_val) {
    ret_stdcall(eax_val, 0);
}

std::string RfVm::read_cstr(uint32_t guest_va, size_t max_len) const {
    if (guest_va == 0) return {};
    std::string out;
    out.reserve(64);
    for (size_t i = 0; i < max_len; ++i) {
        uint8_t* p = translate_ptr(guest_va + static_cast<uint32_t>(i), 1);
        if (!p) break;
        if (*p == 0) break;
        out.push_back(static_cast<char>(*p));
    }
    return out;
}

std::u16string RfVm::read_wstr(uint32_t guest_va, size_t max_chars) const {
    if (guest_va == 0) return {};
    std::u16string out;
    for (size_t i = 0; i < max_chars; ++i) {
        uint16_t ch = read_u16(guest_va + static_cast<uint32_t>(i * 2));
        if (ch == 0) break;
        out.push_back(static_cast<char16_t>(ch));
    }
    return out;
}

void RfVm::write_cstr(uint32_t guest_va, const std::string& s, size_t buf_cap) {
    if (guest_va == 0 || buf_cap == 0) return;
    size_t n = std::min(s.size(), buf_cap - 1);
    if (uint8_t* p = translate_ptr(guest_va, static_cast<uint32_t>(n + 1))) {
        if (n > 0) std::memcpy(p, s.data(), n);
        p[n] = 0;
    }
}

uint32_t RfVm::heap_alloc(uint32_t size, bool zero) {
    if (size == 0) size = 16;
    uint32_t aligned = (size + 15u) & ~15u;
    if (heap_cursor_ + aligned > kHeapBase + kHeapSize) {
        logf("OUT OF GUEST HEAP requesting %u bytes", size);
        return 0;
    }
    uint32_t addr = heap_cursor_;
    heap_cursor_ += aligned;
    heap_blocks_[addr] = { addr, size, true };
    if (zero) {
        if (uint8_t* p = translate_ptr(addr, aligned)) {
            std::memset(p, 0, aligned);
        }
    }
    return addr;
}

uint32_t RfVm::heap_realloc(uint32_t ptr, uint32_t new_size, bool zero) {
    if (ptr == 0) return heap_alloc(new_size, zero);
    uint32_t old_size = heap_size(ptr);
    uint32_t nptr = heap_alloc(new_size, zero);
    if (!nptr) return 0;
    uint32_t copy_n = std::min(old_size, new_size);
    if (copy_n > 0) {
        uint8_t* src = translate_ptr(ptr, copy_n);
        uint8_t* dst = translate_ptr(nptr, copy_n);
        if (src && dst) std::memcpy(dst, src, copy_n);
    }
    heap_free(ptr);
    return nptr;
}

bool RfVm::heap_free(uint32_t ptr) {
    if (ptr == 0) return true;
    auto it = heap_blocks_.find(ptr);
    if (it != heap_blocks_.end()) {
        it->second.in_use = false;
        return true;
    }
    return false;
}

uint32_t RfVm::heap_size(uint32_t ptr) const {
    auto it = heap_blocks_.find(ptr);
    return (it != heap_blocks_.end()) ? it->second.size : 0;
}

uint32_t RfVm::alloc_cstr(const std::string& s) {
    uint32_t addr = heap_alloc(static_cast<uint32_t>(s.size() + 1), false);
    if (addr) write_cstr(addr, s, s.size() + 1);
    return addr;
}

uint32_t RfVm::alloc_wstr(const std::u16string& s) {
    uint32_t addr = heap_alloc(static_cast<uint32_t>((s.size() + 1) * 2), true);
    if (addr) {
        for (size_t i = 0; i < s.size(); ++i) {
            write_u16(addr + static_cast<uint32_t>(i * 2), static_cast<uint16_t>(s[i]));
        }
    }
    return addr;
}

const ImportEntry* RfVm::find_import_by_thunk(uint32_t thunk_va) const {
    auto it = thunk_to_import_.find(thunk_va);
    if (it == thunk_to_import_.end()) return nullptr;
    return &imports_[it->second];
}

const std::string& RfVm::thunk_label(uint32_t thunk_va) const {
    static const std::string kUnknown = "<unknown>";
    auto it = thunk_labels_.find(thunk_va);
    return it != thunk_labels_.end() ? it->second : kUnknown;
}

} // namespace rf::vm
