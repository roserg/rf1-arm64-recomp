#include "rf_recomp_rt.h"

namespace rf::recomp {

RecompFn g_aot_dispatch[kTextSpan] = {};

void CpuCtx::load_from_vm(rf::vm::RfVm& v) {
    bind_vm(v);
    auto* saved = v.active_regs();
    v.set_active_regs(nullptr);
    eax = v.reg32(rf::vm::X86_REG_EAX);
    ecx = v.reg32(rf::vm::X86_REG_ECX);
    edx = v.reg32(rf::vm::X86_REG_EDX);
    ebx = v.reg32(rf::vm::X86_REG_EBX);
    esp = v.reg32(rf::vm::X86_REG_ESP);
    ebp = v.reg32(rf::vm::X86_REG_EBP);
    esi = v.reg32(rf::vm::X86_REG_ESI);
    edi = v.reg32(rf::vm::X86_REG_EDI);
    eip = v.reg32(rf::vm::X86_REG_EIP);
    unpack_eflags(v.reg32(rf::vm::X86_REG_EFLAGS));
    ftop = 0;
    fsw = 0;
    fcw = 0x027Fu;
    std::memset(fempty, 1, sizeof(fempty));
    v.set_active_regs(saved);
}

void CpuCtx::store_to_vm(rf::vm::RfVm& v) const {
    auto* saved = v.active_regs();
    v.set_active_regs(nullptr);
    v.set_reg32(rf::vm::X86_REG_EAX, eax);
    v.set_reg32(rf::vm::X86_REG_ECX, ecx);
    v.set_reg32(rf::vm::X86_REG_EDX, edx);
    v.set_reg32(rf::vm::X86_REG_EBX, ebx);
    v.set_reg32(rf::vm::X86_REG_ESP, esp);
    v.set_reg32(rf::vm::X86_REG_EBP, ebp);
    v.set_reg32(rf::vm::X86_REG_ESI, esi);
    v.set_reg32(rf::vm::X86_REG_EDI, edi);
    v.set_reg32(rf::vm::X86_REG_EIP, eip);
    v.set_reg32(rf::vm::X86_REG_EFLAGS, pack_eflags());
    v.set_active_regs(saved);
}

void CpuCtx::on_unmapped_call(uint32_t target_va) {
    uint32_t ret = r32(esp);
    vm->logf("[AOT-MISS] Unmapped call target=0x%08X caller=0x%08X ESP=0x%08X (aot=%llu hooks=%llu)",
             target_va, ret, esp,
             static_cast<unsigned long long>(aot_calls),
             static_cast<unsigned long long>(hook_calls));
    if (!vm->game_dir().empty()) {
        std::string p = vm->game_dir() + "/rf_last_error.txt";
        if (FILE* f = std::fopen(p.c_str(), "w")) {
            std::fprintf(f, "AOT-MISS target=0x%08X caller=0x%08X esp=0x%08X aot=%llu hooks=%llu\n",
                         target_va, ret, esp,
                         static_cast<unsigned long long>(aot_calls),
                         static_cast<unsigned long long>(hook_calls));
            std::fclose(f);
        }
    }
    vm->request_stop(-24);
}

bool run_aot_from_winmain(rf::vm::RfVm& vm, std::atomic<bool>& running) {
    if (!running.load() || vm.stopped()) return false;

    uint32_t ep = vm.entry_point();
    CpuCtx ctx;
    ctx.load_from_vm(vm);
    vm.set_active_regs(&ctx);
    vm.logf("Entering 100%% Pure Native ARM64 AOT (zero-Unicorn) at PE entry 0x%08X!", ep);

    try {
        ctx.call_va(ep);
    } catch (const AotStopException&) {
        vm.logf("Pure AOT unwound cleanly on stop request (exit=%d)", vm.exit_code());
    }

    vm.set_active_regs(nullptr);
    ctx.store_to_vm(vm);
    vm.logf("Exited Pure Native ARM64 AOT (aot=%llu hooks=%llu miss=%llu stopped=%d)",
            static_cast<unsigned long long>(ctx.aot_calls),
            static_cast<unsigned long long>(ctx.hook_calls),
            static_cast<unsigned long long>(ctx.fallback_calls),
            vm.stopped() ? 1 : 0);
    return !vm.stopped() || vm.exit_code() == 0;
}

} // namespace rf::recomp
