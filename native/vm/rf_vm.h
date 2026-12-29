#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace rf::vm {

class RfVm;

using ThunkHandler = std::function<void(RfVm& vm, uint32_t thunk_addr)>;

enum X86Reg : int {
    X86_REG_EAX = 0,
    X86_REG_ECX,
    X86_REG_EDX,
    X86_REG_EBX,
    X86_REG_ESP,
    X86_REG_EBP,
    X86_REG_ESI,
    X86_REG_EDI,
    X86_REG_EIP,
    X86_REG_EFLAGS,
};

struct GuestRegion {
    uint32_t base = 0;
    uint32_t size = 0;
    uint8_t* host = nullptr;
};

struct ImportEntry {
    uint32_t iat_va = 0;
    uint32_t thunk_va = 0;
    std::string dll;
    std::string name;
    uint16_t ordinal = 0;
    bool by_ordinal = false;
};

// Direct x86-32 register overlay used by native ARM64 AOT execution
struct FastRegs {
    uint32_t eax = 0, ecx = 0, edx = 0, ebx = 0;
    uint32_t esp = 0, ebp = 0, esi = 0, edi = 0;
    uint32_t eip = 0;
    uint32_t eflags = 0x202u;
};

class RfVm {
public:
    static constexpr uint32_t kImageBase     = 0x00400000u;
    static constexpr uint32_t kImageMaxSize  = 0x01D00000u; // 29 MB covers 0x00400000..0x02100000
    static constexpr uint32_t kStackBase     = 0x0F000000u;
    static constexpr uint32_t kStackSize     = 0x00400000u; // 4 MB
    static constexpr uint32_t kStackInitEsp  = 0x0F3FF000u;
    static constexpr uint32_t kHeapBase      = 0x10000000u;
    static constexpr uint32_t kHeapSize      = 0x08000000u; // 128 MB
    static constexpr uint32_t kSysBase       = 0x7EFD0000u; // TEB + PEB
    static constexpr uint32_t kSysSize       = 0x00020000u; // 128 KB
    static constexpr uint32_t kTebBase       = 0x7EFDD000u;
    static constexpr uint32_t kPebBase       = 0x7EFDE000u;
    static constexpr uint32_t kThunkBase     = 0xF0000000u;
    static constexpr uint32_t kThunkSize     = 0x00020000u; // 128 KB (up to 32768 thunks)

    RfVm();
    ~RfVm();

    RfVm(const RfVm&) = delete;
    RfVm& operator=(const RfVm&) = delete;

    bool init(const std::string& game_dir);
    void shutdown();

    bool load_rf_exe(const std::string& exe_path);
    void set_default_thunk_handler(ThunkHandler handler);
    uint32_t register_thunk(const std::string& label, ThunkHandler handler);
    bool register_import_handler(const std::string& dll_lower, const std::string& name, ThunkHandler handler);
    bool hook_guest_address(uint32_t guest_va, const std::string& label, ThunkHandler handler, bool patch_jmp = true);

    void request_stop(int exit_code = 0);

    // Register helpers
    uint32_t reg32(int reg) const;
    void set_reg32(int reg, uint32_t val);

    // Guest memory helpers
    uint32_t read_u32(uint32_t guest_va) const;
    uint16_t read_u16(uint32_t guest_va) const;
    uint8_t  read_u8(uint32_t guest_va) const;
    void write_u32(uint32_t guest_va, uint32_t val);
    void write_u16(uint32_t guest_va, uint16_t val);
    void write_u8(uint32_t guest_va, uint8_t val);

    // Read N-th 32-bit stack argument (0-indexed: [ESP+4], [ESP+8], ...)
    uint32_t stack_arg(uint32_t index) const;
    uint32_t return_addr() const;

    // Return from stdcall (pops return addr + arg_bytes) or cdecl (pops return addr only)
    void ret_stdcall(uint32_t eax_val, uint32_t arg_count);
    void ret_cdecl(uint32_t eax_val);

    // Direct host pointer translation into mapped 32-bit guest memory
    uint8_t* translate_ptr(uint32_t guest_va, uint32_t min_bytes = 1) const;
    uint8_t* region_base(uint32_t base_va) const;

    // Native ARM64 AOT execution integration
    void set_active_regs(FastRegs* regs) { active_regs_ = regs; }
    FastRegs* active_regs() const { return active_regs_; }
    uint32_t find_patched_hook(uint32_t guest_va) const;
    bool invoke_thunk_direct(uint32_t thunk_va);

    void set_resolution(int w, int h) { res_w_ = w; res_h_ = h; }
    int res_w() const { return res_w_; }
    int res_h() const { return res_h_; }
    void set_mod_name(const std::string& m) { mod_name_ = m; }
    const std::string& mod_name() const { return mod_name_; }
    void set_launch_level(const std::string& lvl) { launch_level_ = lvl; }
    const std::string& launch_level() const { return launch_level_; }
    std::string read_cstr(uint32_t guest_va, size_t max_len = 4096) const;
    std::u16string read_wstr(uint32_t guest_va, size_t max_chars = 2048) const;
    void write_cstr(uint32_t guest_va, const std::string& s, size_t buf_cap);

    // Guest 32-bit heap allocator (lives inside kHeapBase..kHeapBase+kHeapSize)
    uint32_t heap_alloc(uint32_t size, bool zero = false);
    uint32_t heap_realloc(uint32_t ptr, uint32_t new_size, bool zero = false);
    bool heap_free(uint32_t ptr);
    uint32_t heap_size(uint32_t ptr) const;
    uint32_t alloc_cstr(const std::string& s);
    uint32_t alloc_wstr(const std::u16string& s);

    // Accessors
    const std::string& game_dir() const { return game_dir_; }
    uint32_t entry_point() const { return entry_point_; }
    uint32_t image_base() const { return image_base_; }
    const std::vector<ImportEntry>& imports() const { return imports_; }
    const ImportEntry* find_import_by_thunk(uint32_t thunk_va) const;
    const std::string& thunk_label(uint32_t thunk_va) const;
    uint64_t thunk_calls() const { return thunk_calls_; }
    int exit_code() const { return exit_code_; }
    bool stopped() const { return stop_requested_.load(std::memory_order_relaxed); }

    // Logging callback
    using LogFn = std::function<void(const char* msg)>;
    void set_logger(LogFn fn) { logger_ = std::move(fn); }
    void logf(const char* fmt, ...) const;

private:
    bool map_region(uint32_t base, uint32_t size);
    void setup_teb();

    std::string game_dir_;
    std::string mod_name_;
    std::string launch_level_;
    uint32_t image_base_ = kImageBase;
    uint32_t entry_point_ = 0;
    std::atomic<bool> stop_requested_{false};
    int exit_code_ = 0;
    uint64_t thunk_calls_ = 0;

    std::vector<GuestRegion> regions_;
    std::vector<ImportEntry> imports_;
    std::unordered_map<uint32_t, size_t> thunk_to_import_;
    std::unordered_map<uint32_t, ThunkHandler> thunk_handlers_;
    std::unordered_map<uint32_t, std::string> thunk_labels_;
    std::unordered_map<uint32_t, uint32_t> patched_hooks_; // guest_va -> thunk_va
    ThunkHandler default_thunk_handler_;
    uint32_t next_thunk_va_ = kThunkBase;
    FastRegs regs_ {};
    FastRegs* active_regs_ = nullptr;
    int res_w_ = 1280;
    int res_h_ = 800;

    struct HeapBlock {
        uint32_t addr = 0;
        uint32_t size = 0;
        bool in_use = false;
    };
    uint32_t heap_cursor_ = kHeapBase + 0x1000;
    std::unordered_map<uint32_t, HeapBlock> heap_blocks_;

    LogFn logger_;
};

} // namespace rf::vm
