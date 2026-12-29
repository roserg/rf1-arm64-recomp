#include "win32_shims.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

namespace rf::shims {

namespace {

static constexpr uint64_t kWinEpochDiffSec = 11644473600ULL;

static uint64_t unix_to_filetime(time_t t) {
    if (t < 86400) t = time(nullptr);
    if (t < 86400) t = 1766707200; // fallback 2025-12-26
    return (static_cast<uint64_t>(t) + kWinEpochDiffSec) * 10000000ULL;
}

static time_t filetime_to_unix(uint64_t ft) {
    uint64_t secs = ft / 10000000ULL;
    if (secs <= kWinEpochDiffSec + 86400ULL) {
        time_t now = time(nullptr);
        return (now >= 86400) ? now : 1766707200;
    }
    return static_cast<time_t>(secs - kWinEpochDiffSec);
}

static void write_filetime(rf::vm::RfVm& vm, uint32_t va, uint64_t ft) {
    if (!va) return;
    vm.write_u32(va + 0, static_cast<uint32_t>(ft & 0xFFFFFFFFULL));
    vm.write_u32(va + 4, static_cast<uint32_t>(ft >> 32));
}

static uint64_t read_filetime(rf::vm::RfVm& vm, uint32_t va) {
    if (!va) return unix_to_filetime(time(nullptr));
    uint64_t lo = vm.read_u32(va + 0);
    uint64_t hi = vm.read_u32(va + 4);
    return (hi << 32) | lo;
}

static void write_systemtime(rf::vm::RfVm& vm, uint32_t va, const struct tm& t) {
    if (!va) return;
    vm.write_u16(va + 0, static_cast<uint16_t>(t.tm_year + 1900));
    vm.write_u16(va + 2, static_cast<uint16_t>(t.tm_mon + 1));
    vm.write_u16(va + 4, static_cast<uint16_t>(t.tm_wday));
    vm.write_u16(va + 6, static_cast<uint16_t>(t.tm_mday));
    vm.write_u16(va + 8, static_cast<uint16_t>(t.tm_hour));
    vm.write_u16(va + 10, static_cast<uint16_t>(t.tm_min));
    vm.write_u16(va + 12, static_cast<uint16_t>(t.tm_sec));
    vm.write_u16(va + 14, 0);
}

static std::string to_lower(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

static bool wildcard_match_ci(const char* pat, const char* str) {
    while (*pat) {
        if (*pat == '*') {
            while (*pat == '*') ++pat;
            if (!*pat) return true;
            while (*str) {
                if (wildcard_match_ci(pat, str)) return true;
                ++str;
            }
            return false;
        }
        if (*pat == '?') {
            if (!*str) return false;
            ++pat;
            ++str;
        } else {
            char a = static_cast<char>(std::tolower(static_cast<unsigned char>(*pat)));
            char b = static_cast<char>(std::tolower(static_cast<unsigned char>(*str)));
            if (a != b) return false;
            ++pat;
            ++str;
        }
    }
    return *str == 0;
}

static uint64_t monotonic_ns() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

static std::string find_case_insensitive_in_dir(const std::string& dir, const std::string& target) {
    DIR* d = opendir(dir.c_str());
    if (!d) return {};
    std::string target_l = to_lower(target);
    std::string found;
    while (struct dirent* ent = readdir(d)) {
        if (to_lower(ent->d_name) == target_l) {
            found = ent->d_name;
            break;
        }
    }
    closedir(d);
    return found;
}

static uint32_t errno_to_wsa(int err) {
    switch (err) {
        case 0: return 0;
        case EINTR: return 10004;
        case EBADF: return 10009;
        case EACCES: return 10013;
        case EFAULT: return 10014;
        case EINVAL: return 10022;
        case EMFILE: return 10024;
        case EAGAIN:
#if defined(EWOULDBLOCK) && (EWOULDBLOCK != EAGAIN)
        case EWOULDBLOCK:
#endif
            return 10035; // WSAEWOULDBLOCK
        case EINPROGRESS: return 10036;
        case EALREADY: return 10037;
        case ENOTSOCK: return 10038;
        case EDESTADDRREQ: return 10039;
        case EMSGSIZE: return 10040;
        case EPROTOTYPE: return 10041;
        case ENOPROTOOPT: return 10042;
        case EPROTONOSUPPORT: return 10043;
        case EOPNOTSUPP: return 10045;
        case EAFNOSUPPORT: return 10047;
        case EADDRINUSE: return 10048;
        case EADDRNOTAVAIL: return 10049;
        case ENETDOWN: return 10050;
        case ENETUNREACH: return 10051;
        case ECONNABORTED: return 10053;
        case ECONNRESET: return 10054;
        case ENOBUFS: return 10055;
        case EISCONN: return 10056;
        case ENOTCONN: return 10057;
        case ETIMEDOUT: return 10060;
        case ECONNREFUSED: return 10061;
        case EHOSTUNREACH: return 10065;
        default: return 10022;
    }
}

static bool translate_win_sockopt(int win_level, int win_opt, int& posix_level, int& posix_opt) {
    if (win_level == 0xFFFF || win_level == SOL_SOCKET) {
        posix_level = SOL_SOCKET;
        switch (win_opt) {
            case 0x0004: posix_opt = SO_REUSEADDR; return true;
            case 0x0008: posix_opt = SO_KEEPALIVE; return true;
            case 0x0020: posix_opt = SO_BROADCAST; return true;
            case 0x0080: posix_opt = SO_LINGER; return true;
            case 0x1001: posix_opt = SO_SNDBUF; return true;
            case 0x1002: posix_opt = SO_RCVBUF; return true;
            case 0x1005: posix_opt = SO_SNDTIMEO; return true;
            case 0x1006: posix_opt = SO_RCVTIMEO; return true;
            case 0x1007: posix_opt = SO_ERROR; return true;
            case 0x1008: posix_opt = SO_TYPE; return true;
            default: return false;
        }
    }
    if (win_level == IPPROTO_IP || win_level == IPPROTO_TCP || win_level == IPPROTO_UDP) {
        posix_level = win_level;
        posix_opt = win_opt;
        return true;
    }
    return false;
}

static uint32_t detect_local_lan_ipv4_nbo() {
    struct ifaddrs* ifaddr = nullptr;
    if (getifaddrs(&ifaddr) != 0 || !ifaddr) return htonl(INADDR_LOOPBACK);
    uint32_t best = 0;
    for (struct ifaddrs* ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
        auto* sin = reinterpret_cast<struct sockaddr_in*>(ifa->ifa_addr);
        uint32_t ip = sin->sin_addr.s_addr;
        uint32_t host_ip = ntohl(ip);
        if ((host_ip >> 24) == 127u) continue; // skip loopback
        if (host_ip == 0u) continue;
        // Prefer Wi-Fi / LAN private IPv4 (192.168.x.x, 10.x.x.x, 172.16-31.x.x)
        if ((host_ip >> 16) == 0xC0A8u || (host_ip >> 24) == 10u ||
            ((host_ip >> 20) == 0xAC1u)) {
            best = ip;
            break;
        }
        if (best == 0) best = ip;
    }
    freeifaddrs(ifaddr);
    return best ? best : htonl(INADDR_LOOPBACK);
}

} // namespace

std::string get_local_lan_ip() {
    struct in_addr ia {};
    ia.s_addr = detect_local_lan_ipv4_nbo();
    char buf[32] = {};
    inet_ntop(AF_INET, &ia, buf, sizeof(buf));
    return std::string(buf);
}

Win32Environment::Win32Environment(rf::vm::RfVm& vm) : vm_(vm) {}

Win32Environment::~Win32Environment() {
    for (auto& kv : files_) {
        if (kv.second) std::fclose(kv.second);
    }
    files_.clear();
    for (auto& kv : sockets_) {
        if (kv.second >= 0) ::close(kv.second);
    }
    sockets_.clear();
}

std::string Win32Environment::resolve_path(const std::string& win_path) const {
    std::string p = win_path;
    for (char& c : p) {
        if (c == '\\') c = '/';
    }
    // Strip drive prefix like C:/RF/ or C:/
    if (p.size() >= 2 && p[1] == ':') {
        p = p.substr(2);
    }
    while (!p.empty() && p[0] == '/') p.erase(p.begin());
    std::string pl = to_lower(p);
    if (pl == "rf") {
        p.clear();
    } else if (pl.rfind("rf/", 0) == 0) {
        p = p.substr(3);
    }
    if (p.rfind("./", 0) == 0) {
        p = p.substr(2);
    }
    if (p.empty() || p == ".") return vm_.game_dir();

    // Walk segments case-insensitively inside game_dir
    std::string cur = vm_.game_dir();
    size_t start = 0;
    while (start < p.size()) {
        size_t slash = p.find('/', start);
        std::string seg = (slash == std::string::npos) ? p.substr(start) : p.substr(start, slash - start);
        start = (slash == std::string::npos) ? p.size() : slash + 1;
        if (seg.empty() || seg == ".") continue;
        std::string matched = find_case_insensitive_in_dir(cur, seg);
        if (!matched.empty()) {
            cur += "/" + matched;
        } else {
            cur += "/" + seg;
        }
    }
    return cur;
}

void Win32Environment::install() {
    std::string cmd = "\"C:\\RF\\RF.exe\" -windowed";
    if (!vm_.mod_name().empty()) {
        cmd += " -mod " + vm_.mod_name();
    }
    if (!vm_.launch_level().empty()) {
        cmd += " -level " + vm_.launch_level();
    }
    vm_.logf("Win32 CommandLine: %s", cmd.c_str());
    cmd_line_a_ = vm_.alloc_cstr(cmd);
    // Double-NUL terminated ANSI & UTF-16 environment blocks
    env_a_ = vm_.heap_alloc(32, true);
    vm_.write_cstr(env_a_, "PATH=C:\\RF", 30);
    env_w_ = vm_.alloc_wstr(u"PATH=C:\\RF\0");

    // Seed Red Faction registry settings so RF skips launcher / hardware wizard
    auto put_dword = [&](const std::string& k, uint32_t v) {
        std::vector<uint8_t> b(4);
        std::memcpy(b.data(), &v, 4);
        reg_values_[to_lower(k)] = std::move(b);
    };
    auto put_str = [&](const std::string& k, const std::string& s) {
        std::vector<uint8_t> b(s.begin(), s.end());
        b.push_back(0);
        reg_values_[to_lower(k)] = std::move(b);
    };
    put_dword("Resolution Width", static_cast<uint32_t>(vm_.res_w()));
    put_dword("Resolution Height", static_cast<uint32_t>(vm_.res_h()));
    put_dword("Resolution Bit Depth", 32);
    put_dword("Resolution Backbuffer Format", 22); // D3DFMT_X8R8G8B8
    put_dword("Selected Video Card", 0);
    put_dword("Fast Anims", 0);
    put_dword("Disable EAX", 1);
    put_dword("Geometry Cache Size", 32);
    put_dword("UpdateRate", 200000);
    put_dword("ForcePort", 0);
    put_str("ConnectionSpeed", "fast");
    put_str("InstallPath", "C:\\RF");

    vm_.set_default_thunk_handler([this](rf::vm::RfVm& vm, uint32_t thunk_va) {
        vm.logf("UNIMPLEMENTED WIN32 CALL: %s (thunk=0x%08X, caller=0x%08X, arg0=0x%08X, arg1=0x%08X)",
                vm.thunk_label(thunk_va).c_str(),
                thunk_va,
                vm.return_addr(),
                vm.stack_arg(0),
                vm.stack_arg(1));
        vm.request_stop(-2);
    });

    install_kernel32();
    install_user32();
    install_advapi32();
    install_winmm();
    install_gdi32();
    install_ole32();
    install_bink();
    install_wsock32();
    install_msacm32();
}

void Win32Environment::install_kernel32() {
    auto reg = [&](const char* name, rf::vm::ThunkHandler fn) {
        vm_.register_import_handler("kernel32.dll", name, std::move(fn));
    };

    // Process / CRT startup
    reg("GetVersion", [](rf::vm::RfVm& vm, uint32_t) {
        vm.ret_stdcall(0x0A280105u, 0); // Windows XP 5.1 build 2600
    });
    reg("GetVersionExA", [](rf::vm::RfVm& vm, uint32_t) {
        uint32_t p = vm.stack_arg(0);
        if (p) {
            vm.write_u32(p + 4, 5);    // dwMajorVersion
            vm.write_u32(p + 8, 1);    // dwMinorVersion
            vm.write_u32(p + 12, 2600);// dwBuildNumber
            vm.write_u32(p + 16, 2);   // VER_PLATFORM_WIN32_NT
            vm.write_cstr(p + 20, "Service Pack 3", 128);
        }
        vm.ret_stdcall(1, 1);
    });
    reg("GetCommandLineA", [this](rf::vm::RfVm& vm, uint32_t) {
        vm.ret_stdcall(cmd_line_a_, 0);
    });
    reg("GetStartupInfoA", [](rf::vm::RfVm& vm, uint32_t) {
        uint32_t p = vm.stack_arg(0);
        if (uint8_t* ptr = vm.translate_ptr(p, 68)) {
            std::memset(ptr, 0, 68);
            vm.write_u32(p, 68);
        }
        vm.ret_stdcall(0, 1);
    });
    reg("GetEnvironmentStrings", [this](rf::vm::RfVm& vm, uint32_t) {
        vm.ret_stdcall(env_a_, 0);
    });
    reg("GetEnvironmentStringsW", [this](rf::vm::RfVm& vm, uint32_t) {
        vm.ret_stdcall(env_w_, 0);
    });
    reg("FreeEnvironmentStringsA", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 1); });
    reg("FreeEnvironmentStringsW", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 1); });
    reg("GetEnvironmentVariableA", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 3); });
    reg("SetEnvironmentVariableA", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 2); });

    reg("GetModuleHandleA", [this](rf::vm::RfVm& vm, uint32_t) {
        uint32_t name_p = vm.stack_arg(0);
        if (name_p == 0) {
            vm.ret_stdcall(rf::vm::RfVm::kImageBase, 1);
            return;
        }
        std::string name = to_lower(vm.read_cstr(name_p));
        vm.logf("GetModuleHandleA(%s)", name.c_str());
        if (name.find("rf.exe") != std::string::npos) {
            vm.ret_stdcall(rf::vm::RfVm::kImageBase, 1);
            return;
        }
        for (const auto& kv : loaded_modules_) {
            if (kv.second == name) {
                vm.ret_stdcall(kv.first, 1);
                return;
            }
        }
        uint32_t h = 0x70000000u + static_cast<uint32_t>(loaded_modules_.size() * 0x10000u);
        loaded_modules_[h] = name;
        vm.ret_stdcall(h, 1);
    });
    reg("GetModuleFileNameA", [](rf::vm::RfVm& vm, uint32_t) {
        uint32_t buf = vm.stack_arg(1);
        uint32_t sz = vm.stack_arg(2);
        std::string p = "C:\\RF\\RF.exe";
        vm.write_cstr(buf, p, sz);
        vm.ret_stdcall(static_cast<uint32_t>(std::min<size_t>(p.size(), sz ? sz - 1 : 0)), 3);
    });
    reg("LoadLibraryA", [this](rf::vm::RfVm& vm, uint32_t) {
        std::string name = to_lower(vm.read_cstr(vm.stack_arg(0)));
        uint32_t h = 0x71000000u + static_cast<uint32_t>(loaded_modules_.size() * 0x10000u);
        loaded_modules_[h] = name;
        vm.logf("LoadLibraryA(%s) -> 0x%08X", name.c_str(), h);
        vm.ret_stdcall(h, 1);
    });
    reg("FreeLibrary", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 1); });
    reg("GetProcAddress", [this](rf::vm::RfVm& vm, uint32_t) {
        uint32_t hmod = vm.stack_arg(0);
        uint32_t proc_p = vm.stack_arg(1);
        std::string proc = (proc_p < 0x10000u) ? ("#" + std::to_string(proc_p)) : vm.read_cstr(proc_p);
        uint32_t fn = resolve_dynamic_proc(hmod, proc);
        vm.logf("GetProcAddress(0x%08X, %s) -> 0x%08X", hmod, proc.c_str(), fn);
        vm.ret_stdcall(fn, 2);
    });

    // Heap & Virtual Memory
    reg("HeapCreate", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0x10000000u, 3); });
    reg("HeapDestroy", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 1); });
    reg("HeapAlloc", [](rf::vm::RfVm& vm, uint32_t) {
        uint32_t flags = vm.stack_arg(1);
        uint32_t bytes = vm.stack_arg(2);
        uint32_t ptr = vm.heap_alloc(bytes, (flags & 0x08u) != 0);
        vm.ret_stdcall(ptr, 3);
    });
    reg("HeapReAlloc", [](rf::vm::RfVm& vm, uint32_t) {
        uint32_t flags = vm.stack_arg(1);
        uint32_t ptr = vm.stack_arg(2);
        uint32_t bytes = vm.stack_arg(3);
        uint32_t nptr = vm.heap_realloc(ptr, bytes, (flags & 0x08u) != 0);
        vm.ret_stdcall(nptr, 4);
    });
    reg("HeapFree", [](rf::vm::RfVm& vm, uint32_t) {
        uint32_t ptr = vm.stack_arg(2);
        vm.heap_free(ptr);
        vm.ret_stdcall(1, 3);
    });
    reg("HeapSize", [](rf::vm::RfVm& vm, uint32_t) {
        uint32_t ptr = vm.stack_arg(2);
        vm.ret_stdcall(vm.heap_size(ptr), 3);
    });
    reg("VirtualAlloc", [](rf::vm::RfVm& vm, uint32_t) {
        uint32_t addr = vm.stack_arg(0);
        uint32_t size = vm.stack_arg(1);
        if (addr != 0 && vm.translate_ptr(addr, 1) != nullptr) {
            vm.ret_stdcall(addr, 4);
            return;
        }
        uint32_t ptr = vm.heap_alloc(size, true);
        vm.ret_stdcall(ptr, 4);
    });
    reg("VirtualFree", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 3); });
    reg("VirtualQuery", [](rf::vm::RfVm& vm, uint32_t) {
        uint32_t addr = vm.stack_arg(0);
        uint32_t buf = vm.stack_arg(1);
        uint32_t len = vm.stack_arg(2);
        if (buf && len >= 28) {
            vm.write_u32(buf + 0, addr & ~0xFFFu);
            vm.write_u32(buf + 4, addr & ~0xFFFu);
            vm.write_u32(buf + 8, 0x04); // PAGE_READWRITE
            vm.write_u32(buf + 12, 0x10000);
            vm.write_u32(buf + 16, 0x1000); // MEM_COMMIT
            vm.write_u32(buf + 20, 0x04);
            vm.write_u32(buf + 24, 0x20000); // MEM_PRIVATE
            vm.ret_stdcall(28, 3);
        } else {
            vm.ret_stdcall(0, 3);
        }
    });
    reg("GlobalLock", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(vm.stack_arg(0), 1); });
    reg("GlobalUnlock", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 1); });
    reg("GlobalMemoryStatus", [](rf::vm::RfVm& vm, uint32_t) {
        uint32_t p = vm.stack_arg(0);
        if (p) {
            vm.write_u32(p + 0, 32);
            vm.write_u32(p + 4, 25);                 // dwMemoryLoad
            vm.write_u32(p + 8, 512u * 1024 * 1024); // dwTotalPhys
            vm.write_u32(p + 12, 384u * 1024 * 1024);// dwAvailPhys
            vm.write_u32(p + 16, 512u * 1024 * 1024);
            vm.write_u32(p + 20, 384u * 1024 * 1024);
            vm.write_u32(p + 24, 0x7FFF0000u);
            vm.write_u32(p + 28, 0x70000000u);
        }
        vm.ret_stdcall(0, 1);
    });

    // Stdio & Codepage / CRT helpers
    reg("GetStdHandle", [](rf::vm::RfVm& vm, uint32_t) {
        uint32_t which = vm.stack_arg(0);
        if (which == 0xFFFFFFF6u) vm.ret_stdcall(1, 1);      // STDIN
        else if (which == 0xFFFFFFF5u) vm.ret_stdcall(2, 1); // STDOUT
        else if (which == 0xFFFFFFF4u) vm.ret_stdcall(3, 1); // STDERR
        else vm.ret_stdcall(0xFFFFFFFFu, 1);
    });
    reg("SetStdHandle", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 2); });
    reg("SetHandleCount", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(vm.stack_arg(0), 1); });
    reg("GetFileType", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(2, 1); }); // FILE_TYPE_CHAR
    reg("GetACP", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1252, 0); });
    reg("GetOEMCP", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(437, 0); });
    reg("GetCPInfo", [](rf::vm::RfVm& vm, uint32_t) {
        uint32_t p = vm.stack_arg(1);
        if (uint8_t* ptr = vm.translate_ptr(p, 20)) {
            std::memset(ptr, 0, 20);
            vm.write_u32(p, 1); // MaxCharSize = 1
            vm.write_u8(p + 4, '?');
        }
        vm.ret_stdcall(1, 2);
    });
    reg("WideCharToMultiByte", [](rf::vm::RfVm& vm, uint32_t) {
        uint32_t src = vm.stack_arg(2);
        int32_t src_len = static_cast<int32_t>(vm.stack_arg(3));
        uint32_t dst = vm.stack_arg(4);
        int32_t dst_len = static_cast<int32_t>(vm.stack_arg(5));
        int count = 0;
        if (src_len < 0) {
            while (vm.read_u16(src + count * 2) != 0) count++;
            count++; // include NUL
        } else {
            count = src_len;
        }
        if (dst && dst_len > 0) {
            int n = std::min(count, dst_len);
            for (int i = 0; i < n; ++i) {
                uint16_t ch = vm.read_u16(src + i * 2);
                vm.write_u8(dst + i, ch < 128 ? static_cast<uint8_t>(ch) : '?');
            }
            vm.ret_stdcall(static_cast<uint32_t>(n), 8);
        } else {
            vm.ret_stdcall(static_cast<uint32_t>(count), 8);
        }
    });
    reg("MultiByteToWideChar", [](rf::vm::RfVm& vm, uint32_t) {
        uint32_t src = vm.stack_arg(2);
        int32_t src_len = static_cast<int32_t>(vm.stack_arg(3));
        uint32_t dst = vm.stack_arg(4);
        int32_t dst_len = static_cast<int32_t>(vm.stack_arg(5));
        int count = 0;
        if (src_len < 0) {
            while (vm.read_u8(src + count) != 0) count++;
            count++;
        } else {
            count = src_len;
        }
        if (dst && dst_len > 0) {
            int n = std::min(count, dst_len);
            for (int i = 0; i < n; ++i) {
                vm.write_u16(dst + i * 2, vm.read_u8(src + i));
            }
            vm.ret_stdcall(static_cast<uint32_t>(n), 6);
        } else {
            vm.ret_stdcall(static_cast<uint32_t>(count), 6);
        }
    });
    reg("GetStringTypeA", [](rf::vm::RfVm& vm, uint32_t) {
        uint32_t src = vm.stack_arg(2);
        int32_t len = static_cast<int32_t>(vm.stack_arg(3));
        uint32_t out = vm.stack_arg(4);
        int n = len < 0 ? static_cast<int>(vm.read_cstr(src).size() + 1) : len;
        for (int i = 0; i < n; ++i) {
            unsigned char c = vm.read_u8(src + i);
            uint16_t t = 0;
            if (std::isupper(c)) t |= 0x0001;
            if (std::islower(c)) t |= 0x0002;
            if (std::isdigit(c)) t |= 0x0004;
            if (std::isspace(c)) t |= 0x0008;
            if (std::ispunct(c)) t |= 0x0010;
            if (std::iscntrl(c)) t |= 0x0020;
            if (c == ' ' || c == '\t') t |= 0x0040;
            if (std::isxdigit(c)) t |= 0x0080;
            if (std::isalpha(c)) t |= 0x0100;
            vm.write_u16(out + i * 2, t);
        }
        vm.ret_stdcall(1, 5);
    });
    reg("GetStringTypeW", [](rf::vm::RfVm& vm, uint32_t) {
        uint32_t src = vm.stack_arg(1);
        int32_t len = static_cast<int32_t>(vm.stack_arg(2));
        uint32_t out = vm.stack_arg(3);
        int n = len < 0 ? 1 : len;
        for (int i = 0; i < n; ++i) {
            uint16_t wc = vm.read_u16(src + i * 2);
            unsigned char c = wc < 128 ? static_cast<unsigned char>(wc) : 0;
            uint16_t t = 0;
            if (std::isupper(c)) t |= 0x0001;
            if (std::islower(c)) t |= 0x0002;
            if (std::isdigit(c)) t |= 0x0004;
            if (std::isspace(c)) t |= 0x0008;
            if (std::ispunct(c)) t |= 0x0010;
            if (std::iscntrl(c)) t |= 0x0020;
            if (c == ' ' || c == '\t') t |= 0x0040;
            if (std::isxdigit(c)) t |= 0x0080;
            if (std::isalpha(c)) t |= 0x0100;
            vm.write_u16(out + i * 2, t);
        }
        vm.ret_stdcall(1, 4);
    });
    reg("LCMapStringA", [](rf::vm::RfVm& vm, uint32_t) {
        uint32_t flags = vm.stack_arg(1);
        uint32_t src = vm.stack_arg(2);
        int32_t slen = static_cast<int32_t>(vm.stack_arg(3));
        uint32_t dst = vm.stack_arg(4);
        int32_t dlen = static_cast<int32_t>(vm.stack_arg(5));
        int n = slen < 0 ? static_cast<int>(vm.read_cstr(src).size() + 1) : slen;
        if (dst && dlen > 0) {
            int c = std::min(n, dlen);
            for (int i = 0; i < c; ++i) {
                unsigned char ch = vm.read_u8(src + i);
                if (flags & 0x100) ch = static_cast<unsigned char>(std::tolower(ch));
                if (flags & 0x200) ch = static_cast<unsigned char>(std::toupper(ch));
                vm.write_u8(dst + i, ch);
            }
            vm.ret_stdcall(static_cast<uint32_t>(c), 6);
        } else {
            vm.ret_stdcall(static_cast<uint32_t>(n), 6);
        }
    });
    reg("LCMapStringW", [](rf::vm::RfVm& vm, uint32_t) {
        int32_t slen = static_cast<int32_t>(vm.stack_arg(3));
        uint32_t dst = vm.stack_arg(4);
        int32_t dlen = static_cast<int32_t>(vm.stack_arg(5));
        int n = slen < 0 ? 1 : slen;
        if (dst && dlen > 0) {
            uint32_t src = vm.stack_arg(2);
            int c = std::min(n, dlen);
            for (int i = 0; i < c; ++i) vm.write_u16(dst + i * 2, vm.read_u16(src + i * 2));
            vm.ret_stdcall(static_cast<uint32_t>(c), 6);
        } else {
            vm.ret_stdcall(static_cast<uint32_t>(n), 6);
        }
    });
    reg("CompareStringA", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(2, 6); });
    reg("CompareStringW", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(2, 6); });

    // File I/O
    reg("CreateFileA", [this](rf::vm::RfVm& vm, uint32_t) {
        std::string wpath = vm.read_cstr(vm.stack_arg(0));
        uint32_t access = vm.stack_arg(1);
        uint32_t disp = vm.stack_arg(4);
        std::string host_path = resolve_path(wpath);
        const char* mode = "rb";
        bool want_write = (access & 0x40000000u) != 0;
        if (want_write) {
            if (disp == 1 || disp == 2) mode = "w+b"; // CREATE_NEW / CREATE_ALWAYS
            else if (disp == 4) mode = "a+b";         // OPEN_ALWAYS
            else mode = "r+b";
            // Ensure parent directory exists for savegame/config writes
            size_t sl = host_path.find_last_of('/');
            if (sl != std::string::npos && sl > 0) {
                mkdir(host_path.substr(0, sl).c_str(), 0755);
            }
        }
        FILE* f = std::fopen(host_path.c_str(), mode);
        if (!f && want_write && disp == 3) { // OPEN_EXISTING fallback
            f = std::fopen(host_path.c_str(), "rb");
        }
        if (!f) {
            vm.logf("CreateFileA(%s -> %s, disp=%u) FAILED", wpath.c_str(), host_path.c_str(), disp);
            last_error_ = 2; // ERROR_FILE_NOT_FOUND
            vm.ret_stdcall(0xFFFFFFFFu, 7);
            return;
        }
        uint32_t h = next_handle_++;
        files_[h] = f;
        file_paths_[h] = host_path;
        if (h < 0x118u) {
            vm.logf("CreateFileA(%s -> %s) -> handle=0x%X", wpath.c_str(), host_path.c_str(), h);
        }
        vm.ret_stdcall(h, 7);
    });
    reg("ReadFile", [this](rf::vm::RfVm& vm, uint32_t) {
        uint32_t h = vm.stack_arg(0);
        uint32_t buf = vm.stack_arg(1);
        uint32_t n = vm.stack_arg(2);
        uint32_t read_p = vm.stack_arg(3);
        auto it = files_.find(h);
        if (it == files_.end() || !it->second) {
            vm.ret_stdcall(0, 5);
            return;
        }
        uint8_t* dst = vm.translate_ptr(buf, n);
        size_t got = dst ? std::fread(dst, 1, n, it->second) : 0;
        if (read_p) vm.write_u32(read_p, static_cast<uint32_t>(got));
        vm.ret_stdcall(1, 5);
    });
    reg("WriteFile", [this](rf::vm::RfVm& vm, uint32_t) {
        uint32_t h = vm.stack_arg(0);
        uint32_t buf = vm.stack_arg(1);
        uint32_t n = vm.stack_arg(2);
        uint32_t written_p = vm.stack_arg(3);
        uint8_t* src = vm.translate_ptr(buf, n);
        if (h == 2 || h == 3) {
            if (src && n > 0) {
                std::string s(reinterpret_cast<const char*>(src), n);
                vm.logf("[GUEST STDOUT] %s", s.c_str());
            }
            if (written_p) vm.write_u32(written_p, n);
            vm.ret_stdcall(1, 5);
            return;
        }
        auto it = files_.find(h);
        if (it == files_.end() || !it->second) {
            vm.ret_stdcall(0, 5);
            return;
        }
        size_t put = src ? std::fwrite(src, 1, n, it->second) : 0;
        if (written_p) vm.write_u32(written_p, static_cast<uint32_t>(put));
        vm.ret_stdcall(1, 5);
    });
    reg("SetFilePointer", [this](rf::vm::RfVm& vm, uint32_t) {
        uint32_t h = vm.stack_arg(0);
        int32_t dist = static_cast<int32_t>(vm.stack_arg(1));
        uint32_t method = vm.stack_arg(3);
        auto it = files_.find(h);
        if (it == files_.end() || !it->second) {
            vm.ret_stdcall(0xFFFFFFFFu, 4);
            return;
        }
        int whence = (method == 1) ? SEEK_CUR : (method == 2 ? SEEK_END : SEEK_SET);
        std::fseek(it->second, dist, whence);
        long pos = std::ftell(it->second);
        vm.ret_stdcall(static_cast<uint32_t>(pos), 4);
    });
    reg("GetFileSize", [this](rf::vm::RfVm& vm, uint32_t) {
        uint32_t h = vm.stack_arg(0);
        uint32_t hi_p = vm.stack_arg(1);
        auto it = files_.find(h);
        if (it == files_.end() || !it->second) {
            vm.ret_stdcall(0xFFFFFFFFu, 2);
            return;
        }
        long cur = std::ftell(it->second);
        std::fseek(it->second, 0, SEEK_END);
        long sz = std::ftell(it->second);
        std::fseek(it->second, cur, SEEK_SET);
        if (hi_p) vm.write_u32(hi_p, 0);
        vm.ret_stdcall(static_cast<uint32_t>(sz), 2);
    });
    reg("FlushFileBuffers", [this](rf::vm::RfVm& vm, uint32_t) {
        auto it = files_.find(vm.stack_arg(0));
        if (it != files_.end() && it->second) std::fflush(it->second);
        vm.ret_stdcall(1, 1);
    });
    reg("SetEndOfFile", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 1); });
    reg("CloseHandle", [this](rf::vm::RfVm& vm, uint32_t) {
        uint32_t h = vm.stack_arg(0);
        auto it = files_.find(h);
        if (it != files_.end()) {
            if (it->second) std::fclose(it->second);
            files_.erase(it);
            file_paths_.erase(h);
        }
        vm.ret_stdcall(1, 1);
    });
    reg("GetFileAttributesA", [this](rf::vm::RfVm& vm, uint32_t) {
        std::string hp = resolve_path(vm.read_cstr(vm.stack_arg(0)));
        struct stat st {};
        if (stat(hp.c_str(), &st) != 0) {
            vm.ret_stdcall(0xFFFFFFFFu, 1);
        } else {
            vm.ret_stdcall(S_ISDIR(st.st_mode) ? 0x10u : 0x80u, 1);
        }
    });
    reg("SetFileAttributesA", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 2); });
    reg("DeleteFileA", [this](rf::vm::RfVm& vm, uint32_t) {
        std::string hp = resolve_path(vm.read_cstr(vm.stack_arg(0)));
        int ok = (unlink(hp.c_str()) == 0) ? 1 : 0;
        vm.ret_stdcall(static_cast<uint32_t>(ok), 1);
    });
    reg("MoveFileA", [this](rf::vm::RfVm& vm, uint32_t) {
        std::string a = resolve_path(vm.read_cstr(vm.stack_arg(0)));
        std::string b = resolve_path(vm.read_cstr(vm.stack_arg(1)));
        int ok = (std::rename(a.c_str(), b.c_str()) == 0) ? 1 : 0;
        vm.ret_stdcall(static_cast<uint32_t>(ok), 2);
    });
    reg("CreateDirectoryA", [this](rf::vm::RfVm& vm, uint32_t) {
        std::string hp = resolve_path(vm.read_cstr(vm.stack_arg(0)));
        mkdir(hp.c_str(), 0755);
        vm.ret_stdcall(1, 2);
    });
    reg("GetCurrentDirectoryA", [this](rf::vm::RfVm& vm, uint32_t) {
        uint32_t len = vm.stack_arg(0);
        uint32_t buf = vm.stack_arg(1);
        vm.write_cstr(buf, current_dir_, len);
        vm.ret_stdcall(static_cast<uint32_t>(current_dir_.size()), 2);
    });
    reg("SetCurrentDirectoryA", [this](rf::vm::RfVm& vm, uint32_t) {
        current_dir_ = vm.read_cstr(vm.stack_arg(0));
        vm.ret_stdcall(1, 1);
    });
    reg("GetFullPathNameA", [](rf::vm::RfVm& vm, uint32_t) {
        std::string in = vm.read_cstr(vm.stack_arg(0));
        uint32_t buflen = vm.stack_arg(1);
        uint32_t buf = vm.stack_arg(2);
        uint32_t file_part = vm.stack_arg(3);
        std::string out = (in.size() >= 2 && in[1] == ':') ? in : ("C:\\RF\\" + in);
        vm.write_cstr(buf, out, buflen);
        if (file_part) {
            size_t pos = out.find_last_of("\\/");
            vm.write_u32(file_part, buf + (pos == std::string::npos ? 0 : static_cast<uint32_t>(pos + 1)));
        }
        vm.ret_stdcall(static_cast<uint32_t>(out.size()), 4);
    });
    reg("GetDriveTypeA", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(3, 1); }); // DRIVE_FIXED
    reg("GetVolumeInformationA", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 8); });
    reg("SearchPathA", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 6); });

    auto fill_find_data = [](rf::vm::RfVm& vm, uint32_t fd_va, const std::string& dir, const std::string& name) {
        if (uint8_t* p = vm.translate_ptr(fd_va, 320)) {
            std::memset(p, 0, 320);
        }
        struct stat st {};
        std::string full = dir + "/" + name;
        time_t mt = time(nullptr);
        if (stat(full.c_str(), &st) == 0) {
            vm.write_u32(fd_va + 0, S_ISDIR(st.st_mode) ? 0x10u : 0x80u);
            vm.write_u32(fd_va + 32, static_cast<uint32_t>(st.st_size));
            if (st.st_mtime > 86400) mt = st.st_mtime;
        }
        uint64_t ft = unix_to_filetime(mt);
        write_filetime(vm, fd_va + 4, ft);  // ftCreationTime
        write_filetime(vm, fd_va + 12, ft); // ftLastAccessTime
        write_filetime(vm, fd_va + 20, ft); // ftLastWriteTime
        vm.write_cstr(fd_va + 44, name, 260);
    };
    reg("FindFirstFileA", [this, fill_find_data](rf::vm::RfVm& vm, uint32_t) {
        std::string wpat = vm.read_cstr(vm.stack_arg(0));
        uint32_t fd_va = vm.stack_arg(1);
        std::string p = wpat;
        for (char& c : p) if (c == '\\') c = '/';
        size_t slash = p.find_last_of('/');
        std::string dir_part = (slash == std::string::npos) ? "" : p.substr(0, slash);
        std::string pat_part = (slash == std::string::npos) ? p : p.substr(slash + 1);
        std::string host_dir = resolve_path(dir_part);

        FindState st;
        st.dir = host_dir;
        if (DIR* d = opendir(host_dir.c_str())) {
            while (struct dirent* ent = readdir(d)) {
                if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
                if (wildcard_match_ci(pat_part.c_str(), ent->d_name)) {
                    st.matches.emplace_back(ent->d_name);
                }
            }
            closedir(d);
        }
        std::sort(st.matches.begin(), st.matches.end());
        vm.logf("FindFirstFileA(%s -> %s / %s) -> %zu matches",
                wpat.c_str(), host_dir.c_str(), pat_part.c_str(), st.matches.size());
        if (st.matches.empty()) {
            last_error_ = 2;
            vm.ret_stdcall(0xFFFFFFFFu, 2);
            return;
        }
        fill_find_data(vm, fd_va, st.dir, st.matches[0]);
        st.index = 1;
        uint32_t h = next_handle_++;
        find_handles_[h] = std::move(st);
        vm.ret_stdcall(h, 2);
    });
    reg("FindNextFileA", [this, fill_find_data](rf::vm::RfVm& vm, uint32_t) {
        uint32_t h = vm.stack_arg(0);
        uint32_t fd_va = vm.stack_arg(1);
        auto it = find_handles_.find(h);
        if (it == find_handles_.end() || it->second.index >= it->second.matches.size()) {
            last_error_ = 18; // ERROR_NO_MORE_FILES
            vm.ret_stdcall(0, 2);
            return;
        }
        fill_find_data(vm, fd_va, it->second.dir, it->second.matches[it->second.index++]);
        vm.ret_stdcall(1, 2);
    });
    reg("FindClose", [this](rf::vm::RfVm& vm, uint32_t) {
        find_handles_.erase(vm.stack_arg(0));
        vm.ret_stdcall(1, 1);
    });

    // Timing & System
    reg("QueryPerformanceFrequency", [](rf::vm::RfVm& vm, uint32_t) {
        uint32_t p = vm.stack_arg(0);
        if (p) { vm.write_u32(p, 1000000u); vm.write_u32(p + 4, 0); }
        vm.ret_stdcall(1, 1);
    });
    reg("QueryPerformanceCounter", [](rf::vm::RfVm& vm, uint32_t) {
        uint32_t p = vm.stack_arg(0);
        uint64_t us = monotonic_ns() / 1000ull;
        if (p) {
            vm.write_u32(p, static_cast<uint32_t>(us & 0xFFFFFFFFull));
            vm.write_u32(p + 4, static_cast<uint32_t>(us >> 32));
        }
        vm.ret_stdcall(1, 1);
    });
    reg("Sleep", [](rf::vm::RfVm& vm, uint32_t) {
        uint32_t ms = vm.stack_arg(0);
        // Subtract 1ms like Dash Faction so frame-pacer Sleep never oversleeps past 120 FPS (8.33ms)
        if (ms > 1 && ms < 200) usleep((ms - 1u) * 1000u);
        vm.ret_stdcall(0, 1);
    });
    reg("GetSystemTime", [](rf::vm::RfVm& vm, uint32_t) {
        uint32_t p = vm.stack_arg(0);
        time_t now = time(nullptr);
        struct tm t {};
        gmtime_r(&now, &t);
        write_systemtime(vm, p, t);
        vm.ret_stdcall(0, 1);
    });
    reg("GetLocalTime", [](rf::vm::RfVm& vm, uint32_t) {
        uint32_t p = vm.stack_arg(0);
        time_t now = time(nullptr);
        struct tm t {};
        localtime_r(&now, &t);
        write_systemtime(vm, p, t);
        vm.ret_stdcall(0, 1);
    });
    reg("GetSystemTimeAsFileTime", [](rf::vm::RfVm& vm, uint32_t) {
        write_filetime(vm, vm.stack_arg(0), unix_to_filetime(time(nullptr)));
        vm.ret_stdcall(0, 1);
    });
    reg("GetFileTime", [this](rf::vm::RfVm& vm, uint32_t) {
        uint32_t h = vm.stack_arg(0);
        time_t mt = time(nullptr);
        auto it = files_.find(h);
        if (it != files_.end() && it->second) {
            struct stat st {};
            if (fstat(fileno(it->second), &st) == 0 && st.st_mtime > 86400) {
                mt = st.st_mtime;
            }
        }
        uint64_t ft = unix_to_filetime(mt);
        write_filetime(vm, vm.stack_arg(1), ft);
        write_filetime(vm, vm.stack_arg(2), ft);
        write_filetime(vm, vm.stack_arg(3), ft);
        vm.ret_stdcall(1, 4);
    });
    reg("FileTimeToLocalFileTime", [](rf::vm::RfVm& vm, uint32_t) {
        uint64_t ft = read_filetime(vm, vm.stack_arg(0));
        time_t ut = filetime_to_unix(ft);
        struct tm lt {};
        localtime_r(&ut, &lt);
        // Apply local timezone offset to convert UTC FILETIME -> Local FILETIME
        time_t local_as_utc = ut + lt.tm_gmtoff;
        write_filetime(vm, vm.stack_arg(1), unix_to_filetime(local_as_utc));
        vm.ret_stdcall(1, 2);
    });
    reg("FileTimeToSystemTime", [](rf::vm::RfVm& vm, uint32_t) {
        uint64_t ft = read_filetime(vm, vm.stack_arg(0));
        time_t ut = filetime_to_unix(ft);
        struct tm t {};
        gmtime_r(&ut, &t);
        write_systemtime(vm, vm.stack_arg(1), t);
        vm.ret_stdcall(1, 2);
    });
    reg("FileTimeToDosDateTime", [](rf::vm::RfVm& vm, uint32_t) {
        uint64_t ft = read_filetime(vm, vm.stack_arg(0));
        time_t ut = filetime_to_unix(ft);
        struct tm t {};
        gmtime_r(&ut, &t);
        int yr = std::max(1980, t.tm_year + 1900) - 1980;
        uint16_t fdate = static_cast<uint16_t>(((yr & 0x7F) << 9) | (((t.tm_mon + 1) & 0x0F) << 5) | (t.tm_mday & 0x1F));
        uint16_t ftime = static_cast<uint16_t>(((t.tm_hour & 0x1F) << 11) | ((t.tm_min & 0x3F) << 5) | ((t.tm_sec / 2) & 0x1F));
        if (uint32_t p = vm.stack_arg(1)) vm.write_u16(p, fdate);
        if (uint32_t p = vm.stack_arg(2)) vm.write_u16(p, ftime);
        vm.ret_stdcall(1, 3);
    });
    reg("GetTimeZoneInformation", [](rf::vm::RfVm& vm, uint32_t) {
        uint32_t p = vm.stack_arg(0);
        if (uint8_t* ptr = vm.translate_ptr(p, 172)) std::memset(ptr, 0, 172);
        vm.ret_stdcall(0, 1);
    });
    reg("GetSystemInfo", [](rf::vm::RfVm& vm, uint32_t) {
        uint32_t p = vm.stack_arg(0);
        if (uint8_t* ptr = vm.translate_ptr(p, 36)) std::memset(ptr, 0, 36);
        vm.write_u32(p + 4, 4096); // dwPageSize
        vm.write_u32(p + 20, 1);   // dwNumberOfProcessors
        vm.write_u32(p + 24, 586); // PROCESSOR_INTEL_PENTIUM
        vm.ret_stdcall(0, 1);
    });

    // Threads, TLS, Sync, Errors, Misc
    reg("InitializeCriticalSection", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 1); });
    reg("DeleteCriticalSection", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 1); });
    reg("EnterCriticalSection", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 1); });
    reg("LeaveCriticalSection", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 1); });
    reg("InterlockedIncrement", [](rf::vm::RfVm& vm, uint32_t) {
        uint32_t p = vm.stack_arg(0);
        uint32_t v = vm.read_u32(p) + 1;
        vm.write_u32(p, v);
        vm.ret_stdcall(v, 1);
    });
    reg("InterlockedDecrement", [](rf::vm::RfVm& vm, uint32_t) {
        uint32_t p = vm.stack_arg(0);
        uint32_t v = vm.read_u32(p) - 1;
        vm.write_u32(p, v);
        vm.ret_stdcall(v, 1);
    });
    reg("TlsAlloc", [this](rf::vm::RfVm& vm, uint32_t) {
        uint32_t idx = next_tls_++;
        tls_values_[idx] = 0;
        vm.ret_stdcall(idx, 0);
    });
    reg("TlsGetValue", [this](rf::vm::RfVm& vm, uint32_t) {
        uint32_t idx = vm.stack_arg(0);
        vm.ret_stdcall(tls_values_[idx], 1);
    });
    reg("TlsSetValue", [this](rf::vm::RfVm& vm, uint32_t) {
        tls_values_[vm.stack_arg(0)] = vm.stack_arg(1);
        vm.ret_stdcall(1, 2);
    });
    reg("GetCurrentThreadId", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0x1004, 0); });
    reg("GetCurrentProcess", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0xFFFFFFFFu, 0); });
    reg("GetLastError", [this](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(last_error_, 0); });
    reg("SetLastError", [this](rf::vm::RfVm& vm, uint32_t) { last_error_ = vm.stack_arg(0); vm.ret_stdcall(0, 1); });
    reg("CreateMutexA", [this](rf::vm::RfVm& vm, uint32_t) { last_error_ = 0; vm.ret_stdcall(next_handle_++, 3); });
    reg("CreateEventA", [this](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(next_handle_++, 4); });
    reg("SetEvent", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 1); });
    reg("WaitForSingleObject", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 2); });
    reg("CreateThread", [this](rf::vm::RfVm& vm, uint32_t) {
        vm.logf("CreateThread(start=0x%08X, param=0x%08X) [stubbed]", vm.stack_arg(2), vm.stack_arg(3));
        uint32_t tid_p = vm.stack_arg(5);
        if (tid_p) vm.write_u32(tid_p, 0x2000);
        vm.ret_stdcall(next_handle_++, 6);
    });
    reg("TerminateThread", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 2); });
    reg("SetThreadPriority", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 2); });
    reg("GetThreadPriority", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 1); });
    reg("SetPriorityClass", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 2); });
    reg("GetPriorityClass", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0x20, 1); });
    reg("SetUnhandledExceptionFilter", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 1); });
    reg("UnhandledExceptionFilter", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 1); });
    reg("IsBadReadPtr", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 2); });
    reg("IsBadWritePtr", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 2); });
    reg("IsBadCodePtr", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 1); });
    reg("OutputDebugStringA", [](rf::vm::RfVm& vm, uint32_t) {
        vm.logf("[OutputDebugStringA] %s", vm.read_cstr(vm.stack_arg(0)).c_str());
        vm.ret_stdcall(0, 1);
    });
    reg("lstrcpyA", [](rf::vm::RfVm& vm, uint32_t) {
        uint32_t dst = vm.stack_arg(0);
        std::string s = vm.read_cstr(vm.stack_arg(1));
        vm.write_cstr(dst, s, s.size() + 1);
        vm.ret_stdcall(dst, 2);
    });
    reg("lstrlenA", [](rf::vm::RfVm& vm, uint32_t) {
        vm.ret_stdcall(static_cast<uint32_t>(vm.read_cstr(vm.stack_arg(0)).size()), 1);
    });
    reg("ExitProcess", [](rf::vm::RfVm& vm, uint32_t) {
        int code = static_cast<int>(vm.stack_arg(0));
        vm.logf("ExitProcess(%d)", code);
        vm.request_stop(code);
    });
    reg("TerminateProcess", [](rf::vm::RfVm& vm, uint32_t) {
        int code = static_cast<int>(vm.stack_arg(1));
        vm.logf("TerminateProcess(%d)", code);
        vm.request_stop(code);
    });
    reg("RaiseException", [](rf::vm::RfVm& vm, uint32_t) {
        vm.logf("RaiseException(code=0x%08X)", vm.stack_arg(0));
        vm.request_stop(-3);
    });
    reg("RtlUnwind", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 4); });
}

void Win32Environment::install_user32() {
    auto reg = [&](const char* name, rf::vm::ThunkHandler fn) {
        vm_.register_import_handler("user32.dll", name, std::move(fn));
    };

    reg("RegisterClassExA", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 1); });
    reg("CreateWindowExA", [](rf::vm::RfVm& vm, uint32_t) {
        vm.logf("CreateWindowExA(title='%s')", vm.read_cstr(vm.stack_arg(2)).c_str());
        vm.ret_stdcall(0x00010001u, 12);
    });
    reg("ShowWindow", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 2); });
    reg("UpdateWindow", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 1); });
    reg("SetForegroundWindow", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 1); });
    reg("SetActiveWindow", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0x00010001u, 1); });
    reg("SetWindowPos", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 7); });
    reg("SetWindowLongA", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 3); });
    reg("SetWindowTextA", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 2); });
    reg("GetWindowTextA", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 3); });
    reg("FindWindowA", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 2); });
    reg("EnumWindows", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 2); });
    reg("LoadIconA", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 2); });
    reg("LoadCursorA", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 2); });
    reg("ShowCursor", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 1); });
    reg("ClipCursor", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 1); });
    reg("GetCursorPos", [](rf::vm::RfVm& vm, uint32_t) {
        uint32_t p = vm.stack_arg(0);
        if (p) { vm.write_u32(p, 640); vm.write_u32(p + 4, 400); }
        vm.ret_stdcall(1, 1);
    });
    reg("SetCursorPos", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 2); });
    reg("ScreenToClient", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 2); });
    reg("ClientToScreen", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 2); });
    reg("GetClientRect", [](rf::vm::RfVm& vm, uint32_t) {
        uint32_t p = vm.stack_arg(1);
        if (p) {
            vm.write_u32(p + 0, 0);
            vm.write_u32(p + 4, 0);
            vm.write_u32(p + 8, 1280);
            vm.write_u32(p + 12, 800);
        }
        vm.ret_stdcall(1, 2);
    });
    reg("AdjustWindowRect", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 3); });
    reg("GetSystemMetrics", [](rf::vm::RfVm& vm, uint32_t) {
        uint32_t idx = vm.stack_arg(0);
        uint32_t v = 0;
        if (idx == 0) v = 1280;
        else if (idx == 1) v = 800;
        vm.ret_stdcall(v, 1);
    });
    reg("SystemParametersInfoA", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 4); });
    reg("PeekMessageA", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 5); });
    reg("WaitMessage", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 0); });
    reg("TranslateMessage", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 1); });
    reg("DispatchMessageA", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 1); });
    reg("DefWindowProcA", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 4); });
    reg("PostMessageA", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 4); });
    reg("GetMessageTime", [](rf::vm::RfVm& vm, uint32_t) {
        vm.ret_stdcall(static_cast<uint32_t>(monotonic_ns() / 1000000ull), 0);
    });
    reg("GetAsyncKeyState", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 1); });
    reg("GetKeyboardState", [](rf::vm::RfVm& vm, uint32_t) {
        if (uint8_t* p = vm.translate_ptr(vm.stack_arg(0), 256)) std::memset(p, 0, 256);
        vm.ret_stdcall(1, 1);
    });
    reg("SetKeyboardState", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 1); });
    reg("SetWindowsHookExA", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 4); });
    reg("CallNextHookEx", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 4); });
    reg("GetDC", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0x00020001u, 1); });
    reg("ReleaseDC", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 2); });
    reg("FillRect", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 3); });
    reg("OpenClipboard", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 1); });
    reg("CloseClipboard", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 0); });
    reg("GetClipboardData", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 1); });
    reg("MessageBoxA", [](rf::vm::RfVm& vm, uint32_t) {
        std::string text = vm.read_cstr(vm.stack_arg(1));
        std::string cap = vm.read_cstr(vm.stack_arg(2));
        vm.logf("[MessageBoxA] %s: %s", cap.c_str(), text.c_str());
        vm.ret_stdcall(1, 4); // IDOK
    });
    reg("wsprintfA", [](rf::vm::RfVm& vm, uint32_t) {
        // cdecl!
        uint32_t dst = vm.stack_arg(0);
        std::string fmt = vm.read_cstr(vm.stack_arg(1));
        std::string out;
        uint32_t arg_idx = 2;
        for (size_t i = 0; i < fmt.size(); ++i) {
            if (fmt[i] == '%' && i + 1 < fmt.size()) {
                ++i;
                if (fmt[i] == '%') { out.push_back('%'); continue; }
                while (i < fmt.size() && (std::isdigit(static_cast<unsigned char>(fmt[i])) || fmt[i] == '-' || fmt[i] == '0' || fmt[i] == '.')) ++i;
                char spec = (i < fmt.size()) ? fmt[i] : 0;
                uint32_t v = vm.stack_arg(arg_idx++);
                char tmp[64];
                if (spec == 's') out += vm.read_cstr(v);
                else if (spec == 'd' || spec == 'i') { std::snprintf(tmp, sizeof(tmp), "%d", static_cast<int32_t>(v)); out += tmp; }
                else if (spec == 'u') { std::snprintf(tmp, sizeof(tmp), "%u", v); out += tmp; }
                else if (spec == 'x') { std::snprintf(tmp, sizeof(tmp), "%x", v); out += tmp; }
                else if (spec == 'X') { std::snprintf(tmp, sizeof(tmp), "%X", v); out += tmp; }
                else if (spec == 'c') out.push_back(static_cast<char>(v & 0xFF));
            } else {
                out.push_back(fmt[i]);
            }
        }
        vm.write_cstr(dst, out, out.size() + 1);
        vm.ret_cdecl(static_cast<uint32_t>(out.size()));
    });
    reg("wvsprintfA", [](rf::vm::RfVm& vm, uint32_t) {
        uint32_t dst = vm.stack_arg(0);
        std::string fmt = vm.read_cstr(vm.stack_arg(1));
        uint32_t va_ptr = vm.stack_arg(2);
        std::string out;
        uint32_t arg_off = 0;
        for (size_t i = 0; i < fmt.size(); ++i) {
            if (fmt[i] == '%' && i + 1 < fmt.size()) {
                ++i;
                if (fmt[i] == '%') { out.push_back('%'); continue; }
                while (i < fmt.size() && (std::isdigit(static_cast<unsigned char>(fmt[i])) || fmt[i] == '-' || fmt[i] == '0' || fmt[i] == '.')) ++i;
                char spec = (i < fmt.size()) ? fmt[i] : 0;
                uint32_t v = vm.read_u32(va_ptr + arg_off);
                arg_off += 4;
                char tmp[64];
                if (spec == 's') out += vm.read_cstr(v);
                else if (spec == 'd' || spec == 'i') { std::snprintf(tmp, sizeof(tmp), "%d", static_cast<int32_t>(v)); out += tmp; }
                else if (spec == 'u') { std::snprintf(tmp, sizeof(tmp), "%u", v); out += tmp; }
                else if (spec == 'x') { std::snprintf(tmp, sizeof(tmp), "%x", v); out += tmp; }
                else if (spec == 'X') { std::snprintf(tmp, sizeof(tmp), "%X", v); out += tmp; }
                else if (spec == 'c') out.push_back(static_cast<char>(v & 0xFF));
            } else {
                out.push_back(fmt[i]);
            }
        }
        vm.write_cstr(dst, out, out.size() + 1);
        vm.ret_stdcall(static_cast<uint32_t>(out.size()), 3);
    });
}

void Win32Environment::install_advapi32() {
    auto reg = [&](const char* name, rf::vm::ThunkHandler fn) {
        vm_.register_import_handler("advapi32.dll", name, std::move(fn));
    };
    reg("RegOpenKeyExA", [this](rf::vm::RfVm& vm, uint32_t) {
        std::string sub = vm.read_cstr(vm.stack_arg(1));
        uint32_t out_h = vm.stack_arg(4);
        uint32_t h = next_handle_++;
        reg_handles_[h] = sub;
        if (out_h) vm.write_u32(out_h, h);
        vm.ret_stdcall(0, 5); // ERROR_SUCCESS
    });
    reg("RegCreateKeyExA", [this](rf::vm::RfVm& vm, uint32_t) {
        std::string sub = vm.read_cstr(vm.stack_arg(1));
        uint32_t out_h = vm.stack_arg(7);
        uint32_t h = next_handle_++;
        reg_handles_[h] = sub;
        if (out_h) vm.write_u32(out_h, h);
        vm.ret_stdcall(0, 9);
    });
    reg("RegQueryValueExA", [this](rf::vm::RfVm& vm, uint32_t) {
        std::string name = to_lower(vm.read_cstr(vm.stack_arg(1)));
        uint32_t type_p = vm.stack_arg(3);
        uint32_t data_p = vm.stack_arg(4);
        uint32_t len_p = vm.stack_arg(5);
        auto it = reg_values_.find(name);
        if (it == reg_values_.end()) {
            vm.ret_stdcall(2, 6); // ERROR_FILE_NOT_FOUND
            return;
        }
        const auto& val = it->second;
        if (type_p) vm.write_u32(type_p, val.size() == 4 ? 4u : 1u);
        if (data_p && len_p) {
            uint32_t cap = vm.read_u32(len_p);
            uint32_t copy_n = std::min<uint32_t>(cap, static_cast<uint32_t>(val.size()));
            if (uint8_t* dst = vm.translate_ptr(data_p, copy_n)) {
                std::memcpy(dst, val.data(), copy_n);
            }
            vm.write_u32(len_p, static_cast<uint32_t>(val.size()));
        } else if (len_p) {
            vm.write_u32(len_p, static_cast<uint32_t>(val.size()));
        }
        vm.ret_stdcall(0, 6);
    });
    reg("RegSetValueExA", [this](rf::vm::RfVm& vm, uint32_t) {
        std::string name = to_lower(vm.read_cstr(vm.stack_arg(1)));
        uint32_t data_p = vm.stack_arg(4);
        uint32_t len = vm.stack_arg(5);
        if (uint8_t* src = vm.translate_ptr(data_p, len)) {
            reg_values_[name].assign(src, src + len);
        }
        vm.ret_stdcall(0, 6);
    });
    reg("RegDeleteValueA", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 2); });
    reg("RegDeleteKeyA", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 2); });
    reg("RegCloseKey", [this](rf::vm::RfVm& vm, uint32_t) {
        reg_handles_.erase(vm.stack_arg(0));
        vm.ret_stdcall(0, 1);
    });
    reg("GetUserNameA", [](rf::vm::RfVm& vm, uint32_t) {
        uint32_t buf = vm.stack_arg(0);
        uint32_t len_p = vm.stack_arg(1);
        std::string u = "Parker";
        uint32_t cap = len_p ? vm.read_u32(len_p) : 0;
        vm.write_cstr(buf, u, cap);
        if (len_p) vm.write_u32(len_p, static_cast<uint32_t>(u.size() + 1));
        vm.ret_stdcall(1, 2);
    });
}

void Win32Environment::install_winmm() {
    auto reg = [&](const char* name, rf::vm::ThunkHandler fn) {
        vm_.register_import_handler("winmm.dll", name, std::move(fn));
    };
    reg("timeGetTime", [](rf::vm::RfVm& vm, uint32_t) {
        vm.ret_stdcall(static_cast<uint32_t>(monotonic_ns() / 1000000ull), 0);
    });
    reg("timeBeginPeriod", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 1); });
    reg("timeEndPeriod", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 1); });
    reg("timeSetEvent", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 5); });
    reg("timeKillEvent", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 1); });
    reg("mmioOpenA", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 3); });
    reg("mmioClose", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 2); });
    reg("mmioDescend", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 4); });
    reg("mmioAscend", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 3); });
    reg("mmioRead", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 3); });
    reg("mmioSeek", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 3); });
    reg("mmioGetInfo", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 3); });
    reg("mmioSetInfo", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 3); });
    reg("mmioAdvance", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 3); });
}

void Win32Environment::install_gdi32() {
    auto reg = [&](const char* name, rf::vm::ThunkHandler fn) {
        vm_.register_import_handler("gdi32.dll", name, std::move(fn));
    };
    reg("TextOutA", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 5); });
    reg("SetBkColor", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 2); });
    reg("GetTextExtentPoint32A", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 4); });
    reg("GetStockObject", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 1); });
    reg("SetTextColor", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 2); });
    reg("SetTextAlign", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 2); });
}

void Win32Environment::install_ole32() {
    auto reg = [&](const char* name, rf::vm::ThunkHandler fn) {
        vm_.register_import_handler("ole32.dll", name, std::move(fn));
    };
    reg("CoInitialize", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 1); });
    reg("CoUninitialize", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 0); });
    reg("CoCreateInstance", [](rf::vm::RfVm& vm, uint32_t) {
        vm.logf("CoCreateInstance called [returning E_NOINTERFACE stub]");
        vm.ret_stdcall(0x80004002u, 5);
    });
}

void Win32Environment::install_bink() {
    auto reg = [&](const char* name, rf::vm::ThunkHandler fn) {
        vm_.register_import_handler("binkw32.dll", name, std::move(fn));
    };
    // Skip cutscenes cleanly on initial boot by returning NULL from BinkOpen
    reg("_BinkOpen@8", [](rf::vm::RfVm& vm, uint32_t) {
        vm.logf("BinkOpen(%s) -> skipped", vm.read_cstr(vm.stack_arg(0)).c_str());
        vm.ret_stdcall(0, 2);
    });
    reg("_BinkSetSoundSystem@8", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(1, 2); });
    reg("_BinkOpenDirectSound@4", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 1); });
    reg("_BinkNextFrame@4", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 1); });
    reg("_BinkCopyToBuffer@28", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 7); });
    reg("_BinkDoFrame@4", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 1); });
    reg("_BinkClose@4", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 1); });
    reg("_BinkWait@4", [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 1); });
}

void Win32Environment::install_wsock32() {
    // Real POSIX-backed Winsock 1.1 (wsock32.dll) for LAN & Direct-IP UDP multiplayer
    inet_ntoa_buf_ = vm_.heap_alloc(32, true);
    hostent_va_ = vm_.heap_alloc(32, true);
    hostent_name_va_ = vm_.heap_alloc(128, true);
    hostent_aliases_va_ = vm_.heap_alloc(8, true);
    hostent_addr_list_va_ = vm_.heap_alloc(16, true);
    hostent_addr_va_ = vm_.heap_alloc(8, true);

    auto reg = [&](const char* ord, rf::vm::ThunkHandler fn) {
        vm_.register_import_handler("wsock32.dll", ord, std::move(fn));
    };

    auto lookup_fd = [this](uint32_t h) -> int {
        auto it = sockets_.find(h);
        return (it != sockets_.end()) ? it->second : -1;
    };

    auto read_sockaddr_in = [](rf::vm::RfVm& vm, uint32_t va, struct sockaddr_in& out) -> bool {
        if (!va) return false;
        std::memset(&out, 0, sizeof(out));
        uint16_t fam = vm.read_u16(va + 0);
        out.sin_family = (fam == 2u || fam == 0u) ? AF_INET : fam;
        uint8_t port_b[2] = { vm.read_u8(va + 2), vm.read_u8(va + 3) };
        std::memcpy(&out.sin_port, port_b, 2);
        uint8_t addr_b[4] = { vm.read_u8(va + 4), vm.read_u8(va + 5), vm.read_u8(va + 6), vm.read_u8(va + 7) };
        std::memcpy(&out.sin_addr.s_addr, addr_b, 4);
        return true;
    };

    auto write_sockaddr_in = [](rf::vm::RfVm& vm, uint32_t va, const struct sockaddr_in& in) {
        if (!va) return;
        vm.write_u16(va + 0, static_cast<uint16_t>(AF_INET));
        uint8_t port_b[2] = {};
        std::memcpy(port_b, &in.sin_port, 2);
        vm.write_u8(va + 2, port_b[0]);
        vm.write_u8(va + 3, port_b[1]);
        uint8_t addr_b[4] = {};
        std::memcpy(addr_b, &in.sin_addr.s_addr, 4);
        for (uint32_t i = 0; i < 4; ++i) vm.write_u8(va + 4 + i, addr_b[i]);
        vm.write_u32(va + 8, 0u);
        vm.write_u32(va + 12, 0u);
    };

    // #115 WSAStartup(wVersionRequested, lpWSAData)
    reg("#115", [this](rf::vm::RfVm& vm, uint32_t) {
        uint32_t ver = vm.stack_arg(0);
        uint32_t data_va = vm.stack_arg(1);
        if (data_va) {
            if (uint8_t* p = vm.translate_ptr(data_va, 400)) {
                std::memset(p, 0, 400);
            }
            vm.write_u16(data_va + 0, static_cast<uint16_t>(ver ? (ver & 0xFFFFu) : 0x0101u));
            vm.write_u16(data_va + 2, 0x0101u);
            vm.write_cstr(data_va + 4, "RF1 POSIX Winsock 1.1", 256);
            vm.write_cstr(data_va + 261, "Running", 128);
            vm.write_u16(data_va + 390, 256);
            vm.write_u16(data_va + 392, 65467);
        }
        wsa_last_error_ = 0;
        vm.logf("WSOCK32 WSAStartup OK (LAN IP: %s)", get_local_lan_ip().c_str());
        vm.ret_stdcall(0, 2);
    });

    // #116 WSACleanup()
    reg("#116", [this](rf::vm::RfVm& vm, uint32_t) {
        wsa_last_error_ = 0;
        vm.ret_stdcall(0, 0);
    });

    // #111 WSAGetLastError()
    reg("#111", [this](rf::vm::RfVm& vm, uint32_t) {
        vm.ret_stdcall(wsa_last_error_, 0);
    });

    // #113 WSACancelBlockingCall()
    reg("#113", [](rf::vm::RfVm& vm, uint32_t) {
        vm.ret_stdcall(0, 0);
    });

    // #23 socket(af, type, protocol)
    reg("#23", [this](rf::vm::RfVm& vm, uint32_t) {
        int af = static_cast<int>(vm.stack_arg(0));
        int type = static_cast<int>(vm.stack_arg(1));
        int proto = static_cast<int>(vm.stack_arg(2));
        int p_af = (af == 2) ? AF_INET : af;
        int p_type = (type == 1) ? SOCK_STREAM : ((type == 2) ? SOCK_DGRAM : type);
        int fd = ::socket(p_af, p_type, proto);
        if (fd < 0) {
            wsa_last_error_ = errno_to_wsa(errno);
            vm.logf("WSOCK32 socket(af=%d, type=%d, proto=%d) FAILED errno=%d", af, type, proto, errno);
            vm.ret_stdcall(0xFFFFFFFFu, 3);
            return;
        }
        // Enable SO_REUSEADDR & SO_BROADCAST by default for reliable UDP LAN discovery/hosting
        int one = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (p_type == SOCK_DGRAM) {
            ::setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
        }
        uint32_t h = next_socket_++;
        sockets_[h] = fd;
        wsa_last_error_ = 0;
        vm.logf("WSOCK32 socket(af=%d, type=%d, proto=%d) -> handle=0x%X (fd=%d)", af, type, proto, h, fd);
        vm.ret_stdcall(h, 3);
    });

    // #3 closesocket(s)
    reg("#3", [this](rf::vm::RfVm& vm, uint32_t) {
        uint32_t h = vm.stack_arg(0);
        auto it = sockets_.find(h);
        if (it == sockets_.end()) {
            wsa_last_error_ = 10038; // WSAENOTSOCK
            vm.ret_stdcall(0xFFFFFFFFu, 1);
            return;
        }
        if (it->second >= 0) ::close(it->second);
        sockets_.erase(it);
        wsa_last_error_ = 0;
        vm.ret_stdcall(0, 1);
    });

    // #2 bind(s, name, namelen)
    reg("#2", [this, lookup_fd, read_sockaddr_in](rf::vm::RfVm& vm, uint32_t) {
        uint32_t h = vm.stack_arg(0);
        uint32_t name_va = vm.stack_arg(1);
        int fd = lookup_fd(h);
        if (fd < 0) {
            wsa_last_error_ = 10038;
            vm.ret_stdcall(0xFFFFFFFFu, 3);
            return;
        }
        struct sockaddr_in sin {};
        if (!read_sockaddr_in(vm, name_va, sin)) {
            wsa_last_error_ = 10014;
            vm.ret_stdcall(0xFFFFFFFFu, 3);
            return;
        }
        if (::bind(fd, reinterpret_cast<struct sockaddr*>(&sin), sizeof(sin)) != 0) {
            wsa_last_error_ = errno_to_wsa(errno);
            vm.logf("WSOCK32 bind(0x%X, port=%u) FAILED errno=%d", h, ntohs(sin.sin_port), errno);
            vm.ret_stdcall(0xFFFFFFFFu, 3);
            return;
        }
        wsa_last_error_ = 0;
        vm.logf("WSOCK32 bind(0x%X, port=%u) OK", h, ntohs(sin.sin_port));
        vm.ret_stdcall(0, 3);
    });

    // #12 ioctlsocket(s, cmd, argp)
    reg("#12", [this, lookup_fd](rf::vm::RfVm& vm, uint32_t) {
        uint32_t h = vm.stack_arg(0);
        uint32_t cmd = vm.stack_arg(1);
        uint32_t argp = vm.stack_arg(2);
        int fd = lookup_fd(h);
        if (fd < 0) {
            wsa_last_error_ = 10038;
            vm.ret_stdcall(0xFFFFFFFFu, 3);
            return;
        }
        if (cmd == 0x8004667Eu) { // FIONBIO
            uint32_t nb = argp ? vm.read_u32(argp) : 0u;
            int flags = ::fcntl(fd, F_GETFL, 0);
            if (flags < 0) flags = 0;
            if (nb) flags |= O_NONBLOCK;
            else flags &= ~O_NONBLOCK;
            ::fcntl(fd, F_SETFL, flags);
            wsa_last_error_ = 0;
            vm.ret_stdcall(0, 3);
            return;
        }
        if (cmd == 0x4004667Fu) { // FIONREAD
            int avail = 0;
            if (::ioctl(fd, FIONREAD, &avail) != 0) {
                wsa_last_error_ = errno_to_wsa(errno);
                vm.ret_stdcall(0xFFFFFFFFu, 3);
                return;
            }
            if (argp) vm.write_u32(argp, static_cast<uint32_t>(avail));
            wsa_last_error_ = 0;
            vm.ret_stdcall(0, 3);
            return;
        }
        wsa_last_error_ = 0;
        vm.ret_stdcall(0, 3);
    });

    // #21 setsockopt(s, level, optname, optval, optlen)
    reg("#21", [this, lookup_fd](rf::vm::RfVm& vm, uint32_t) {
        uint32_t h = vm.stack_arg(0);
        int w_lvl = static_cast<int>(vm.stack_arg(1));
        int w_opt = static_cast<int>(vm.stack_arg(2));
        uint32_t val_va = vm.stack_arg(3);
        int optlen = static_cast<int>(vm.stack_arg(4));
        int fd = lookup_fd(h);
        if (fd < 0) {
            wsa_last_error_ = 10038;
            vm.ret_stdcall(0xFFFFFFFFu, 5);
            return;
        }
        int p_lvl = 0, p_opt = 0;
        if (!translate_win_sockopt(w_lvl, w_opt, p_lvl, p_opt) || !val_va || optlen <= 0) {
            wsa_last_error_ = 0;
            vm.ret_stdcall(0, 5);
            return;
        }
        const uint8_t* ptr = vm.translate_ptr(val_va, static_cast<uint32_t>(optlen));
        if (!ptr) {
            wsa_last_error_ = 10014;
            vm.ret_stdcall(0xFFFFFFFFu, 5);
            return;
        }
        if (::setsockopt(fd, p_lvl, p_opt, ptr, static_cast<socklen_t>(optlen)) != 0) {
            wsa_last_error_ = errno_to_wsa(errno);
            vm.ret_stdcall(0xFFFFFFFFu, 5);
            return;
        }
        wsa_last_error_ = 0;
        vm.ret_stdcall(0, 5);
    });

    // #7 getsockopt(s, level, optname, optval, optlen_ptr)
    reg("#7", [this, lookup_fd](rf::vm::RfVm& vm, uint32_t) {
        uint32_t h = vm.stack_arg(0);
        int w_lvl = static_cast<int>(vm.stack_arg(1));
        int w_opt = static_cast<int>(vm.stack_arg(2));
        uint32_t val_va = vm.stack_arg(3);
        uint32_t len_va = vm.stack_arg(4);
        int fd = lookup_fd(h);
        if (fd < 0) {
            wsa_last_error_ = 10038;
            vm.ret_stdcall(0xFFFFFFFFu, 5);
            return;
        }
        int p_lvl = 0, p_opt = 0;
        if (!translate_win_sockopt(w_lvl, w_opt, p_lvl, p_opt) || !val_va || !len_va) {
            wsa_last_error_ = 0;
            vm.ret_stdcall(0, 5);
            return;
        }
        socklen_t slen = static_cast<socklen_t>(vm.read_u32(len_va));
        uint8_t* ptr = vm.translate_ptr(val_va, slen > 0 ? slen : 4u);
        if (!ptr) {
            wsa_last_error_ = 10014;
            vm.ret_stdcall(0xFFFFFFFFu, 5);
            return;
        }
        if (::getsockopt(fd, p_lvl, p_opt, ptr, &slen) != 0) {
            wsa_last_error_ = errno_to_wsa(errno);
            vm.ret_stdcall(0xFFFFFFFFu, 5);
            return;
        }
        if (p_lvl == SOL_SOCKET && p_opt == SO_ERROR && slen >= 4) {
            int perr = 0;
            std::memcpy(&perr, ptr, 4);
            uint32_t werr = errno_to_wsa(perr);
            std::memcpy(ptr, &werr, 4);
        }
        vm.write_u32(len_va, static_cast<uint32_t>(slen));
        wsa_last_error_ = 0;
        vm.ret_stdcall(0, 5);
    });

    // #17 recvfrom(s, buf, len, flags, from, fromlen)
    reg("#17", [this, lookup_fd, write_sockaddr_in](rf::vm::RfVm& vm, uint32_t) {
        uint32_t h = vm.stack_arg(0);
        uint32_t buf_va = vm.stack_arg(1);
        int len = static_cast<int>(vm.stack_arg(2));
        int flags = static_cast<int>(vm.stack_arg(3));
        uint32_t from_va = vm.stack_arg(4);
        uint32_t fromlen_va = vm.stack_arg(5);
        int fd = lookup_fd(h);
        if (fd < 0) {
            wsa_last_error_ = 10038;
            vm.ret_stdcall(0xFFFFFFFFu, 6);
            return;
        }
        if (len <= 0 || !buf_va) {
            wsa_last_error_ = 10022;
            vm.ret_stdcall(0xFFFFFFFFu, 6);
            return;
        }
        uint8_t* dst = vm.translate_ptr(buf_va, static_cast<uint32_t>(len));
        if (!dst) {
            wsa_last_error_ = 10014;
            vm.ret_stdcall(0xFFFFFFFFu, 6);
            return;
        }
        struct sockaddr_in from_sin {};
        socklen_t slen = sizeof(from_sin);
        int p_flags = (flags & 2) ? MSG_PEEK : 0;
        ssize_t n = ::recvfrom(fd, dst, static_cast<size_t>(len), p_flags,
                               from_va ? reinterpret_cast<struct sockaddr*>(&from_sin) : nullptr,
                               from_va ? &slen : nullptr);
        if (n < 0) {
            wsa_last_error_ = errno_to_wsa(errno);
            vm.ret_stdcall(0xFFFFFFFFu, 6);
            return;
        }
        if (from_va) {
            write_sockaddr_in(vm, from_va, from_sin);
            if (fromlen_va) vm.write_u32(fromlen_va, 16u);
        }
        wsa_last_error_ = 0;
        vm.ret_stdcall(static_cast<uint32_t>(n), 6);
    });

    // #20 sendto(s, buf, len, flags, to, tolen)
    reg("#20", [this, lookup_fd, read_sockaddr_in](rf::vm::RfVm& vm, uint32_t) {
        uint32_t h = vm.stack_arg(0);
        uint32_t buf_va = vm.stack_arg(1);
        int len = static_cast<int>(vm.stack_arg(2));
        int flags = static_cast<int>(vm.stack_arg(3));
        uint32_t to_va = vm.stack_arg(4);
        int fd = lookup_fd(h);
        if (fd < 0) {
            wsa_last_error_ = 10038;
            vm.ret_stdcall(0xFFFFFFFFu, 6);
            return;
        }
        if (len < 0 || (!buf_va && len > 0)) {
            wsa_last_error_ = 10014;
            vm.ret_stdcall(0xFFFFFFFFu, 6);
            return;
        }
        const uint8_t* src = (len > 0) ? vm.translate_ptr(buf_va, static_cast<uint32_t>(len)) : nullptr;
        if (len > 0 && !src) {
            wsa_last_error_ = 10014;
            vm.ret_stdcall(0xFFFFFFFFu, 6);
            return;
        }
        struct sockaddr_in to_sin {};
        bool has_to = read_sockaddr_in(vm, to_va, to_sin);
        (void)flags;
        ssize_t n = ::sendto(fd, src, static_cast<size_t>(len), MSG_NOSIGNAL,
                             has_to ? reinterpret_cast<struct sockaddr*>(&to_sin) : nullptr,
                             has_to ? sizeof(to_sin) : 0);
        if (n < 0) {
            wsa_last_error_ = errno_to_wsa(errno);
            vm.ret_stdcall(0xFFFFFFFFu, 6);
            return;
        }
        wsa_last_error_ = 0;
        vm.ret_stdcall(static_cast<uint32_t>(n), 6);
    });

    // #18 select(nfds, readfds, writefds, exceptfds, timeout)
    reg("#18", [this, lookup_fd](rf::vm::RfVm& vm, uint32_t) {
        uint32_t rfds_va = vm.stack_arg(1);
        uint32_t wfds_va = vm.stack_arg(2);
        uint32_t efds_va = vm.stack_arg(3);
        uint32_t tv_va = vm.stack_arg(4);

        fd_set rfds, wfds, efds;
        FD_ZERO(&rfds);
        FD_ZERO(&wfds);
        FD_ZERO(&efds);
        int max_fd = -1;

        auto load_set = [&](uint32_t va, fd_set& dst, std::vector<std::pair<uint32_t, int>>& out_list) {
            if (!va) return;
            uint32_t cnt = std::min(vm.read_u32(va), 64u);
            for (uint32_t i = 0; i < cnt; ++i) {
                uint32_t sh = vm.read_u32(va + 4u + i * 4u);
                int fd = lookup_fd(sh);
                if (fd >= 0 && fd < FD_SETSIZE) {
                    FD_SET(fd, &dst);
                    if (fd > max_fd) max_fd = fd;
                    out_list.push_back({ sh, fd });
                }
            }
        };

        std::vector<std::pair<uint32_t, int>> rlist, wlist, elist;
        load_set(rfds_va, rfds, rlist);
        load_set(wfds_va, wfds, wlist);
        load_set(efds_va, efds, elist);

        struct timeval tv {};
        struct timeval* tv_ptr = nullptr;
        if (tv_va) {
            tv.tv_sec = static_cast<int32_t>(vm.read_u32(tv_va + 0));
            tv.tv_usec = static_cast<int32_t>(vm.read_u32(tv_va + 4));
            tv_ptr = &tv;
        }

        int rc = ::select(max_fd + 1,
                          rfds_va ? &rfds : nullptr,
                          wfds_va ? &wfds : nullptr,
                          efds_va ? &efds : nullptr,
                          tv_ptr);
        if (rc < 0) {
            wsa_last_error_ = errno_to_wsa(errno);
            vm.ret_stdcall(0xFFFFFFFFu, 5);
            return;
        }

        auto store_set = [&](uint32_t va, const fd_set& src, const std::vector<std::pair<uint32_t, int>>& list) {
            if (!va) return;
            uint32_t out_cnt = 0;
            for (const auto& kv : list) {
                if (FD_ISSET(kv.second, &src) && out_cnt < 64u) {
                    vm.write_u32(va + 4u + out_cnt * 4u, kv.first);
                    out_cnt++;
                }
            }
            vm.write_u32(va, out_cnt);
        };
        store_set(rfds_va, rfds, rlist);
        store_set(wfds_va, wfds, wlist);
        store_set(efds_va, efds, elist);
        wsa_last_error_ = 0;
        vm.ret_stdcall(static_cast<uint32_t>(rc), 5);
    });

    // #151 __WSAFDIsSet(fd, set)
    reg("#151", [](rf::vm::RfVm& vm, uint32_t) {
        uint32_t sh = vm.stack_arg(0);
        uint32_t set_va = vm.stack_arg(1);
        uint32_t found = 0;
        if (set_va) {
            uint32_t cnt = std::min(vm.read_u32(set_va), 64u);
            for (uint32_t i = 0; i < cnt; ++i) {
                if (vm.read_u32(set_va + 4u + i * 4u) == sh) {
                    found = 1;
                    break;
                }
            }
        }
        vm.ret_stdcall(found, 2);
    });

    // #8 htonl, #14 ntohl, #9 htons, #15 ntohs
    reg("#8", [](rf::vm::RfVm& vm, uint32_t) {
        vm.ret_stdcall(htonl(vm.stack_arg(0)), 1);
    });
    reg("#14", [](rf::vm::RfVm& vm, uint32_t) {
        vm.ret_stdcall(ntohl(vm.stack_arg(0)), 1);
    });
    reg("#9", [](rf::vm::RfVm& vm, uint32_t) {
        vm.ret_stdcall(htons(static_cast<uint16_t>(vm.stack_arg(0) & 0xFFFFu)), 1);
    });
    reg("#15", [](rf::vm::RfVm& vm, uint32_t) {
        vm.ret_stdcall(ntohs(static_cast<uint16_t>(vm.stack_arg(0) & 0xFFFFu)), 1);
    });

    // #10 inet_addr(cp)
    reg("#10", [](rf::vm::RfVm& vm, uint32_t) {
        std::string s = vm.read_cstr(vm.stack_arg(0), 64);
        in_addr_t addr = ::inet_addr(s.c_str());
        vm.ret_stdcall(static_cast<uint32_t>(addr), 1);
    });

    // #11 inet_ntoa(in_addr)
    reg("#11", [this](rf::vm::RfVm& vm, uint32_t) {
        uint32_t ip = vm.stack_arg(0);
        struct in_addr ia {};
        ia.s_addr = ip;
        char buf[32] = {};
        inet_ntop(AF_INET, &ia, buf, sizeof(buf));
        vm.write_cstr(inet_ntoa_buf_, buf, 32);
        vm.ret_stdcall(inet_ntoa_buf_, 1);
    });

    // #57 gethostname(name, namelen)
    reg("#57", [this](rf::vm::RfVm& vm, uint32_t) {
        uint32_t buf_va = vm.stack_arg(0);
        uint32_t len = vm.stack_arg(1);
        char hn[128] = {};
        if (::gethostname(hn, sizeof(hn) - 1) != 0 || hn[0] == '\0') {
            std::strcpy(hn, "rf1-mobile");
        }
        if (buf_va && len > 0) vm.write_cstr(buf_va, hn, len);
        wsa_last_error_ = 0;
        vm.ret_stdcall(0, 2);
    });

    // #52 gethostbyname(name)
    reg("#52", [this](rf::vm::RfVm& vm, uint32_t) {
        std::string name = vm.read_cstr(vm.stack_arg(0), 128);
        char local_hn[128] = {};
        if (::gethostname(local_hn, sizeof(local_hn) - 1) != 0 || local_hn[0] == '\0') {
            std::strcpy(local_hn, "rf1-mobile");
        }

        uint32_t resolved_ip = 0;
        if (name.empty() || to_lower(name) == to_lower(local_hn) || to_lower(name) == "localhost") {
            resolved_ip = detect_local_lan_ipv4_nbo();
        } else {
            in_addr_t direct = ::inet_addr(name.c_str());
            if (direct != INADDR_NONE) {
                resolved_ip = static_cast<uint32_t>(direct);
            } else {
                struct addrinfo hints {};
                hints.ai_family = AF_INET;
                hints.ai_socktype = SOCK_DGRAM;
                struct addrinfo* res = nullptr;
                if (::getaddrinfo(name.c_str(), nullptr, &hints, &res) == 0 && res) {
                    auto* sin = reinterpret_cast<struct sockaddr_in*>(res->ai_addr);
                    resolved_ip = sin->sin_addr.s_addr;
                    ::freeaddrinfo(res);
                }
            }
        }
        if (resolved_ip == 0) {
            wsa_last_error_ = 11001; // WSAHOST_NOT_FOUND
            vm.ret_stdcall(0, 1);
            return;
        }
        vm.write_cstr(hostent_name_va_, name.empty() ? local_hn : name, 128);
        vm.write_u32(hostent_aliases_va_, 0u);
        vm.write_u32(hostent_addr_va_, resolved_ip);
        vm.write_u32(hostent_addr_list_va_ + 0, hostent_addr_va_);
        vm.write_u32(hostent_addr_list_va_ + 4, 0u);
        // Win32 hostent (16 bytes): h_name, h_aliases, h_addrtype(2), h_length(2), h_addr_list
        vm.write_u32(hostent_va_ + 0, hostent_name_va_);
        vm.write_u32(hostent_va_ + 4, hostent_aliases_va_);
        vm.write_u16(hostent_va_ + 8, static_cast<uint16_t>(AF_INET));
        vm.write_u16(hostent_va_ + 10, 4u);
        vm.write_u32(hostent_va_ + 12, hostent_addr_list_va_);
        wsa_last_error_ = 0;
        vm.ret_stdcall(hostent_va_, 1);
    });

    // #22 shutdown(s, how)
    reg("#22", [this, lookup_fd](rf::vm::RfVm& vm, uint32_t) {
        uint32_t h = vm.stack_arg(0);
        int how = static_cast<int>(vm.stack_arg(1));
        int fd = lookup_fd(h);
        if (fd < 0) {
            wsa_last_error_ = 10038;
            vm.ret_stdcall(0xFFFFFFFFu, 2);
            return;
        }
        ::shutdown(fd, how);
        wsa_last_error_ = 0;
        vm.ret_stdcall(0, 2);
    });
}

void Win32Environment::install_msacm32() {
    auto reg = [&](const char* name, uint32_t argc, uint32_t ret_val) {
        vm_.register_import_handler("msacm32.dll", name, [argc, ret_val](rf::vm::RfVm& vm, uint32_t) {
            vm.ret_stdcall(ret_val, argc);
        });
    };
    reg("acmGetVersion", 0, 0x05000000u);
    reg("acmDriverEnum", 3, 0);
    reg("acmDriverOpen", 3, 1);
    reg("acmDriverClose", 2, 0);
    reg("acmDriverPriority", 3, 0);
    reg("acmDriverDetailsA", 3, 1);
    reg("acmMetrics", 3, 0);
    reg("acmStreamOpen", 8, 1);
    reg("acmStreamSize", 4, 1);
    reg("acmStreamPrepareHeader", 3, 0);
    reg("acmStreamConvert", 3, 0);
    reg("acmStreamUnprepareHeader", 3, 0);
    reg("acmStreamClose", 2, 0);
}

uint32_t Win32Environment::resolve_dynamic_proc(uint32_t hmodule, const std::string& proc_name) {
    std::string mod = loaded_modules_.count(hmodule) ? loaded_modules_[hmodule] : "unknown";
    std::string key = mod + "!" + proc_name;
    auto it = dynamic_procs_.find(key);
    if (it != dynamic_procs_.end()) return it->second;

    rf::vm::ThunkHandler handler;
    if (proc_name == "IsProcessorFeaturePresent") {
        handler = [](rf::vm::RfVm& vm, uint32_t) {
            uint32_t feat = vm.stack_arg(0);
            // 0 = PF_FLOATING_POINT_PRECISION_ERRATA (false), 8 = RDTSC (true)
            uint32_t res = (feat == 8) ? 1u : 0u;
            vm.ret_stdcall(res, 1);
        };
    } else if (proc_name == "GetDiskFreeSpaceExA") {
        handler = [](rf::vm::RfVm& vm, uint32_t) {
            uint32_t p1 = vm.stack_arg(1), p2 = vm.stack_arg(2), p3 = vm.stack_arg(3);
            uint64_t avail = 2ull * 1024 * 1024 * 1024;
            if (p1) { vm.write_u32(p1, static_cast<uint32_t>(avail)); vm.write_u32(p1 + 4, 0); }
            if (p2) { vm.write_u32(p2, static_cast<uint32_t>(avail)); vm.write_u32(p2 + 4, 0); }
            if (p3) { vm.write_u32(p3, static_cast<uint32_t>(avail)); vm.write_u32(p3 + 4, 0); }
            vm.ret_stdcall(1, 4);
        };
    } else if (proc_name == "DirectSoundCreate" || proc_name == "DirectSoundCreate8") {
        handler = [](rf::vm::RfVm& vm, uint32_t) {
            vm.logf("DirectSoundCreate stub -> DSERR_NODRIVER (will hook rf::snd natively)");
            vm.ret_stdcall(0x88780078u, 3);
        };
    } else if (proc_name == "DirectSoundEnumerateA") {
        handler = [](rf::vm::RfVm& vm, uint32_t) { vm.ret_stdcall(0, 2); };
    } else if (proc_name == "DirectInput8Create") {
        handler = [](rf::vm::RfVm& vm, uint32_t) {
            vm.logf("DirectInput8Create stub -> DIERR_GENERIC (will hook rf::input natively)");
            vm.ret_stdcall(0x80004005u, 5);
        };
    } else if (proc_name == "Direct3DCreate8") {
        handler = [](rf::vm::RfVm& vm, uint32_t) {
            vm.logf("Direct3DCreate8 called (caller=0x%08X) -> returning NULL (use gr_d3d hooks)", vm.return_addr());
            vm.ret_stdcall(0, 1);
        };
    } else {
        handler = [key](rf::vm::RfVm& vm, uint32_t) {
            vm.logf("UNHANDLED DYNAMIC CALL: %s (caller=0x%08X, arg0=0x%08X, arg1=0x%08X)",
                    key.c_str(), vm.return_addr(), vm.stack_arg(0), vm.stack_arg(1));
            vm.request_stop(-4);
        };
    }

    uint32_t thunk = vm_.register_thunk(key, std::move(handler));
    dynamic_procs_[key] = thunk;
    return thunk;
}

} // namespace rf::shims
