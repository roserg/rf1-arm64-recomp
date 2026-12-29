#pragma once

#include <cstdint>
#include <string>

#include "vm/rf_vm.h"

namespace rf::shims {

std::string get_local_lan_ip();

class Win32Environment {
public:
    explicit Win32Environment(rf::vm::RfVm& vm);
    ~Win32Environment();

    void install();

    // Helper: resolve a Windows relative or absolute path into game_dir (case-insensitive)
    std::string resolve_path(const std::string& win_path) const;

private:
    void install_kernel32();
    void install_user32();
    void install_advapi32();
    void install_winmm();
    void install_gdi32();
    void install_ole32();
    void install_bink();
    void install_wsock32();
    void install_msacm32();

    uint32_t resolve_dynamic_proc(uint32_t hmodule, const std::string& proc_name);

    rf::vm::RfVm& vm_;
    uint32_t last_error_ = 0;
    uint32_t cmd_line_a_ = 0;
    uint32_t env_a_ = 0;
    uint32_t env_w_ = 0;
    uint32_t next_handle_ = 0x100;
    uint32_t next_tls_ = 1;
    std::string current_dir_ = "C:\\RF";

    std::unordered_map<uint32_t, FILE*> files_;
    std::unordered_map<uint32_t, std::string> file_paths_;
    std::unordered_map<uint32_t, uint32_t> tls_values_;
    std::unordered_map<uint32_t, std::string> loaded_modules_;
    std::unordered_map<std::string, uint32_t> dynamic_procs_;
    std::unordered_map<std::string, std::vector<uint8_t>> reg_values_;
    std::unordered_map<uint32_t, std::string> reg_handles_;
    struct FindState {
        std::vector<std::string> matches;
        std::string dir;
        size_t index = 0;
    };
    std::unordered_map<uint32_t, FindState> find_handles_;

    // POSIX-backed Winsock (wsock32.dll) state
    uint32_t wsa_last_error_ = 0;
    uint32_t next_socket_ = 0x2000;
    std::unordered_map<uint32_t, int> sockets_;
    uint32_t inet_ntoa_buf_ = 0;
    uint32_t hostent_va_ = 0;
    uint32_t hostent_name_va_ = 0;
    uint32_t hostent_aliases_va_ = 0;
    uint32_t hostent_addr_list_va_ = 0;
    uint32_t hostent_addr_va_ = 0;
};

} // namespace rf::shims
