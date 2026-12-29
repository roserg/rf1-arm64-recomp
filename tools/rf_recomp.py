import argparse
import glob
import hashlib
import os
import re
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from rf_disasm import CapstoneX86, load_rf_text

# Official Red Faction PC v1.20 RF.exe SHA-256
EXPECTED_RF120_SHA256 = "b8fb9ab4c9bfc6f2868c30839d6cfc69f84b8c25d7e54eee1325f5b633c9b836"

REG32 = {"eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"}
REG16 = {"ax": "eax", "cx": "ecx", "dx": "edx", "bx": "ebx", "sp": "esp", "bp": "ebp", "si": "esi", "di": "edi"}
REG8L = {"al": "eax", "cl": "ecx", "dl": "edx", "bl": "ebx"}
REG8H = {"ah": "eax", "ch": "ecx", "dh": "edx", "bh": "ebx"}

# Addresses replaced by native GLES3 / input / hot CRT / OHAudio hooks — never lift or call directly as fn_XXXX!
SKIP_HOOKED = {
    # Engine & input hooks
    0x0050BA90,  # rf::debug_error
    0x0051DC70,  # rf::mouse_eval_deltas
    # Hot native ARM64 replacements (rf_hot_native.cpp)
    0x0055F150,  # Crc32::update
    0x00574B9C,  # qsort_swap
    0x00573A10,  # strncpy
    0x00575410,  # strchr
    0x00573B10,  # strrchr
    0x0057C130,  # _stricmp
    0x00573930,  # strstr
    0x00539BE0,  # find_or_alloc_skeleton
    0x0057B830,  # memmove
    0x00575840,  # memcpy
    0x005829A0,  # _strnicmp
    # Native GLES3 renderer hooks (gr_gles3.cpp)
    0x00546A00, 0x00545960, 0x00545230, 0x00544FC0, 0x005508C0, 0x00550980,
    0x00550A30, 0x005468C0, 0x00546730, 0x005477A0, 0x00547A60, 0x00547AC0,
    0x00551450, 0x004F0B20, 0x004F0B90, 0x00550AA0, 0x00551900, 0x005587C0,
    0x00551460, 0x005516E0, 0x00550820, 0x0055CE00, 0x0055CF60, 0x0055CDC0,
    0x0055B520, 0x0055B550, 0x0055D160, 0x0055D190, 0x0055CFA0, 0x0055F5E0,
    0x00553C60, 0x005536C0, 0x004D34D0, 0x0052DE10, 0x0052E9E0, 0x00558550,
    0x00558920, 0x005596C0, 0x00561650,
    # Native OHAudio sound engine hooks (Step 2)
    0x00521340,  # snd_ds_init
    0x00543480,  # snd_pc_change_listener
    0x005434E0,  # snd_pc_do_frame
    0x00543760,  # snd_pc_load_hint
    0x005439D0,  # snd_pc_play
    0x00543A80,  # snd_pc_play_looping
    0x00544180,  # snd_pc_play_3d
    0x005442B0,  # snd_pc_stop
    0x00544360,  # snd_pc_is_playing
    0x00544390,  # snd_pc_set_volume
    0x00544450,  # snd_pc_set_pan
    0x00544680,  # snd_pc_file_exists
    0x00544750,  # snd_pc_is_ds3d_enabled
    0x00544760,  # snd_pc_get_duration
    # Inlined CRT helper
    0x00573528,  # __ftol
}

JCC_COND = {
    "je":  "c.zf", "jz": "c.zf",
    "jne": "!c.zf", "jnz": "!c.zf",
    "jl":  "(c.sf != c.of)", "jnge": "(c.sf != c.of)",
    "jle": "(c.zf || (c.sf != c.of))", "jng": "(c.zf || (c.sf != c.of))",
    "jg":  "(!c.zf && (c.sf == c.of))", "jnle": "(!c.zf && (c.sf == c.of))",
    "jge": "(c.sf == c.of)", "jnl": "(c.sf == c.of)",
    "jb":  "c.cf", "jc": "c.cf", "jnae": "c.cf",
    "jbe": "(c.cf || c.zf)", "jna": "(c.cf || c.zf)",
    "ja":  "(!c.cf && !c.zf)", "jnbe": "(!c.cf && !c.zf)",
    "jae": "!c.cf", "jnc": "!c.cf", "jnb": "!c.cf",
    "js":  "c.sf", "jns": "!c.sf",
    "jo":  "c.of", "jno": "!c.of",
    "jp":  "c.pf", "jpe": "c.pf",
    "jnp": "!c.pf", "jpo": "!c.pf",
}

SETCC_COND = {"set" + k[1:]: v for k, v in JCC_COND.items()}
CMOVCC_COND = {"cmov" + k[1:]: v for k, v in JCC_COND.items()}
FCMOV_COND = {
    "fcmovb": "c.cf",
    "fcmove": "c.zf",
    "fcmovbe": "(c.cf || c.zf)",
    "fcmovu": "c.pf",
    "fcmovnb": "!c.cf",
    "fcmovne": "!c.zf",
    "fcmovnbe": "(!c.cf && !c.zf)",
    "fcmovnu": "!c.pf",
}


class PeImage:
    def __init__(self, exe_path: str):
        with open(exe_path, "rb") as f:
            self.data = f.read()
        e_lfanew = struct.unpack_from("<I", self.data, 0x3C)[0]
        num_sec = struct.unpack_from("<H", self.data, e_lfanew + 6)[0]
        opt_sz = struct.unpack_from("<H", self.data, e_lfanew + 20)[0]
        self.image_base = struct.unpack_from("<I", self.data, e_lfanew + 24 + 28)[0]
        sec_off = e_lfanew + 24 + opt_sz
        self.sections = []
        for i in range(num_sec):
            o = sec_off + i * 40
            name = self.data[o:o + 8].rstrip(b"\x00").decode("ascii", "ignore")
            vsize, vaddr, rsize, roff = struct.unpack_from("<IIII", self.data, o + 8)
            self.sections.append((name, self.image_base + vaddr, vsize, roff, rsize))

    def va_to_off(self, va: int):
        for _, sva, vsize, roff, rsize in self.sections:
            if sva <= va < sva + min(vsize, rsize):
                return roff + (va - sva)
        return None

    def read_u32(self, va: int):
        off = self.va_to_off(va)
        if off is None or off + 4 > len(self.data):
            return None
        return struct.unpack_from("<I", self.data, off)[0]


def parse_imm(s: str):
    s = s.strip()
    try:
        return int(s, 0) & 0xFFFFFFFF
    except ValueError:
        return None


def parse_mem_expr(expr: str, seg: str = ""):
    inner = expr.strip()
    if ":" in inner:
        return None
    toks = re.findall(r'[+-]?[^+-]+', inner.replace(" ", ""))
    parts = []
    for t in toks:
        neg = False
        if t.startswith("+"):
            t = t[1:]
        elif t.startswith("-"):
            neg = True
            t = t[1:]
        if "*" in t:
            a, b = t.split("*", 1)
            if a in REG32:
                scale = int(b, 0)
                term = f"(c.{a} * {scale}u)"
            elif b in REG32:
                scale = int(a, 0)
                term = f"(c.{b} * {scale}u)"
            else:
                return None
        elif t in REG32:
            term = f"c.{t}"
        else:
            val = parse_imm(t)
            if val is None:
                return None
            term = f"{val}u"
        if neg:
            parts.append(f"- {term}")
        else:
            parts.append(f"+ {term}" if parts else term)
    base_expr = " ".join(parts) if parts else "0u"
    if seg == "fs":
        return f"uint32_t(0x7EFDD000u + ({base_expr}))"
    if seg in ("", "ds", "ss", "es", "cs"):
        return f"uint32_t({base_expr})"
    return None


def parse_st_reg(op: str):
    op = op.strip()
    if op == "st":
        return 0
    m = re.match(r'^st\((\d)\)$', op)
    if m:
        return int(m.group(1))
    return None


def operand_info(op: str):
    op = op.strip()
    if op in REG32:
        return ("r32", 32, f"c.{op}", None)
    if op in REG16:
        r = REG16[op]
        return ("r16", 16, f"uint16_t(c.{r} & 0xFFFFu)", r)
    if op in REG8L:
        r = REG8L[op]
        return ("r8l", 8, f"uint8_t(c.{r} & 0xFFu)", r)
    if op in REG8H:
        r = REG8H[op]
        return ("r8h", 8, f"uint8_t((c.{r} >> 8) & 0xFFu)", r)
    m = re.match(r'^(xword|tbyte|qword|dword|word|byte)\s+ptr\s+(?:(fs|gs|es|ds|ss|cs):)?\[(.+)\]$', op)
    if m:
        sz_map = {"xword": 80, "tbyte": 80, "qword": 64, "dword": 32, "word": 16, "byte": 8}
        sz = sz_map[m.group(1)]
        seg = m.group(2) or ""
        addr = parse_mem_expr(m.group(3), seg)
        if addr is None:
            return None
        return ("mem", sz, addr, None)
    m2 = re.match(r'^(?:(fs|gs|es|ds|ss|cs):)?\[(.+)\]$', op)
    if m2:
        seg = m2.group(1) or ""
        addr = parse_mem_expr(m2.group(2), seg)
        if addr is None:
            return None
        return ("lea", 32, addr, None)
    imm = parse_imm(op)
    if imm is not None:
        return ("imm", 32, f"{imm}u", imm)
    return None


def read_op(oi, force_sz=None):
    kind, sz, expr, extra = oi
    sz = force_sz or sz
    if kind == "mem":
        return f"c.r{sz}({expr})"
    if kind == "imm":
        if sz == 8:
            return f"uint8_t({extra & 0xFF}u)"
        if sz == 16:
            return f"uint16_t({extra & 0xFFFF}u)"
        return f"{extra & 0xFFFFFFFF}u"
    return expr


def write_op(oi, val_expr):
    kind, sz, expr, extra = oi
    if kind == "r32":
        return f"{expr} = ({val_expr});"
    if kind == "r16":
        return f"c.{extra} = (c.{extra} & 0xFFFF0000u) | (uint32_t({val_expr}) & 0xFFFFu);"
    if kind == "r8l":
        return f"c.{extra} = (c.{extra} & 0xFFFFFF00u) | (uint32_t({val_expr}) & 0xFFu);"
    if kind == "r8h":
        return f"c.{extra} = (c.{extra} & 0xFFFF00FFu) | ((uint32_t({val_expr}) & 0xFFu) << 8);"
    if kind == "mem":
        return f"c.w{sz}({expr}, {val_expr});"
    return None


def fpu_mem_read(oi):
    if not oi or oi[0] != "mem":
        return None
    if oi[1] == 32:
        return f"double(c.rf32({oi[2]}))"
    if oi[1] == 64:
        return f"c.rf64({oi[2]})"
    if oi[1] == 80:
        return f"c.rf80({oi[2]})"
    return None


def fpu_int_read(oi):
    if not oi or oi[0] != "mem":
        return None
    if oi[1] == 32:
        return f"double(int32_t(c.r32({oi[2]})))"
    if oi[1] == 16:
        return f"double(int16_t(c.r16({oi[2]})))"
    if oi[1] == 64:
        return f"double(int64_t(c.r64({oi[2]})))"
    return None


def try_parse_switch_table(pe: PeImage, ops: str, start_va: int, max_va: int):
    # Match MSVC 6.0 switch jump table: dword ptr [reg*4 + 0xXXXXXXXX] or [0xXXXXXXXX + reg*4]
    m = re.match(r'^dword\s+ptr\s+\[(?:([a-z]{3})\s*\*\s*4\s*\+\s*(0x[0-9a-fA-F]+|\d+)|(0x[0-9a-fA-F]+|\d+)\s*\+\s*([a-z]{3})\s*\*\s*4)\]$', ops.strip())
    if not m:
        return None
    reg = m.group(1) or m.group(4)
    tbl_str = m.group(2) or m.group(3)
    if reg not in REG32:
        return None
    table_va = parse_imm(tbl_str)
    if table_va is None:
        return None
    targets = []
    for idx in range(256):
        entry = pe.read_u32(table_va + idx * 4)
        if entry is None:
            break
        if start_va <= entry < max_va:
            targets.append(entry)
        else:
            break
    if len(targets) < 2:
        return None
    return (f"uint32_t(c.{reg} * 4u + 0x{table_va:08X}u)", sorted(set(targets)))


def lift_function_v3(cs: CapstoneX86, pe: PeImage, data: bytes, start_va: int,
                     text_va: int, text_end: int, all_func_starts: set,
                     max_insns: int = 20000, max_span: int = 0x20000):
    if start_va in SKIP_HOOKED:
        return None
    max_va = min(text_end, start_va + max_span)
    insns = {}
    succs = {}
    work = [start_va]
    visited = set()
    labels = set()
    tail_calls = {}        # addr -> tgt_va
    switch_tables = {}     # addr -> (addr_expr, [targets])
    indirect_tail_jmps = set()
    direct_callees = set()
    has_indirect_or_ext = False

    while work:
        cur = work.pop()
        while cur not in visited:
            if cur < start_va or cur >= max_va or len(insns) >= max_insns:
                return None
            visited.add(cur)
            off = cur - 0x00400000
            dec = cs.disasm(data[off:off + 16], cur, 1)
            if not dec:
                return None
            addr, sz, mnem, ops, raw = dec[0]
            insns[addr] = (addr, sz, mnem, ops)

            if mnem in ("ret", "retn"):
                succs[addr] = []
                break
            elif mnem == "jmp":
                tgt = parse_imm(ops)
                if tgt is not None:
                    # Treat jump to another known function start as a tail call (avoid merging functions)
                    if tgt != start_va and (tgt in all_func_starts or tgt < start_va or tgt >= max_va):
                        tail_calls[addr] = tgt
                        direct_callees.add(tgt)
                        succs[addr] = []
                    else:
                        labels.add(tgt)
                        succs[addr] = [tgt]
                        work.append(tgt)
                else:
                    sw = try_parse_switch_table(pe, ops, start_va, max_va)
                    if sw is not None:
                        addr_expr, sw_tgts = sw
                        switch_tables[addr] = (addr_expr, sw_tgts)
                        for st in sw_tgts:
                            labels.add(st)
                            work.append(st)
                        succs[addr] = list(sw_tgts)
                        has_indirect_or_ext = True
                    else:
                        # Allow indirect memory or register tail jump (e.g. IAT thunk, vtable, SEH/chkstk jmp eax)
                        oi = operand_info(ops)
                        if oi and oi[0] in ("mem", "r32") and oi[1] == 32:
                            indirect_tail_jmps.add(addr)
                            succs[addr] = []
                            has_indirect_or_ext = True
                        else:
                            return None
                break
            elif mnem in JCC_COND or mnem in ("jecxz", "loop", "loope", "loopne"):
                tgt = parse_imm(ops)
                if tgt is None or tgt < start_va or tgt >= max_va:
                    return None
                labels.add(tgt)
                succs[addr] = [addr + sz, tgt]
                work.append(tgt)
                cur = addr + sz
            elif mnem == "call":
                tgt = parse_imm(ops)
                if tgt is not None:
                    if tgt != 0x00573528:
                        direct_callees.add(tgt)
                else:
                    oi = operand_info(ops)
                    if not oi or oi[1] != 32:
                        return None
                    has_indirect_or_ext = True
                succs[addr] = [addr + sz]
                cur = addr + sz
            elif mnem in ("int3", "ud2", "hlt", "int", "syscall", "into", "iret", "iretd"):
                return None
            else:
                succs[addr] = [addr + sz]
                cur = addr + sz

    if not insns:
        return None

    # Emit C++20 statements (using placeholder tokens for direct calls so Pass 2 resolves them!)
    code_by_addr = {}
    fpu_delta = {}
    fpu_exact = True
    needs_fpu_zero = set()

    for addr in sorted(insns.keys()):
        _, sz, mnem, ops = insns[addr]
        parts = [p.strip() for p in ops.split(",")] if ops else []
        stmt = []
        delta = 0

        if mnem in ("nop", "fwait", "wait", "fnop"):
            pass
        elif mnem in ("fnclex", "fclex"):
            stmt.append("c.fsw &= ~0x80FFu;")
        elif mnem in ("fninit", "finit"):
            stmt.append("c.finit();")
        elif mnem == "cpuid":
            stmt.append("c.cpuid();")
        elif mnem in ("xlat", "xlatb"):
            stmt.append("c.eax = (c.eax & 0xFFFFFF00u) | c.r8(c.ebx + (c.eax & 0xFFu));")
        elif mnem == "fxam":
            stmt.append("c.fxam();")
        elif mnem in ("fnsave", "fsave") and len(parts) == 1:
            oi = operand_info(parts[0])
            if not oi or oi[0] not in ("mem", "lea"):
                return None
            stmt.append(f"c.fnsave({oi[2]});")
        elif mnem == "frstor" and len(parts) == 1:
            oi = operand_info(parts[0])
            if not oi or oi[0] not in ("mem", "lea"):
                return None
            stmt.append(f"c.frstor({oi[2]});")
        elif mnem in ("fnstenv", "fstenv") and len(parts) == 1:
            oi = operand_info(parts[0])
            if not oi or oi[0] not in ("mem", "lea"):
                return None
            stmt.append(f"c.fnstenv({oi[2]});")
        elif mnem == "fldenv" and len(parts) == 1:
            oi = operand_info(parts[0])
            if not oi or oi[0] not in ("mem", "lea"):
                return None
            stmt.append(f"c.fldenv({oi[2]});")
        elif mnem in ("ret", "retn"):
            pop_imm = parse_imm(parts[0]) if parts else 0
            if pop_imm is None:
                return None
            stmt.append("c.eip = c.pop32();")
            if pop_imm:
                stmt.append(f"c.esp += {pop_imm}u;")
            stmt.append("return;")
            needs_fpu_zero.add(addr)
        elif mnem == "leave":
            stmt.append("c.esp = c.ebp; c.ebp = c.pop32();")
        elif mnem == "cdq":
            stmt.append("c.edx = (c.eax & 0x80000000u) ? 0xFFFFFFFFu : 0u;")
        elif mnem == "cwde":
            stmt.append("c.eax = uint32_t(int32_t(int16_t(c.eax & 0xFFFFu)));")
        elif mnem == "cbw":
            stmt.append("c.eax = (c.eax & 0xFFFF0000u) | (uint32_t(int16_t(int8_t(c.eax & 0xFFu))) & 0xFFFFu);")
        elif mnem == "cwd":
            stmt.append("c.edx = (c.edx & 0xFFFF0000u) | ((c.eax & 0x8000u) ? 0xFFFFu : 0u);")
        elif mnem == "cld":
            stmt.append("c.df = false;")
        elif mnem == "std":
            stmt.append("c.df = true;")
        elif mnem == "clc":
            stmt.append("c.cf = false;")
        elif mnem == "stc":
            stmt.append("c.cf = true;")
        elif mnem == "cmc":
            stmt.append("c.cf = !c.cf;")
        elif mnem == "sahf":
            stmt.append("c.sahf();")
        elif mnem == "lahf":
            stmt.append("c.lahf();")
        elif mnem == "rdtsc":
            stmt.append("c.rdtsc();")
        elif mnem == "pushal" or mnem == "pushad":
            stmt.append("c.pushad();")
        elif mnem == "popal" or mnem == "popad":
            stmt.append("c.popad();")
        elif mnem == "pushfd":
            stmt.append("c.push32(c.pack_eflags());")
        elif mnem == "popfd":
            stmt.append("c.unpack_eflags(c.pop32());")
        elif mnem == "movsd":
            stmt.append("c.movsd_1();")
        elif mnem == "movsw":
            stmt.append("c.movsw_1();")
        elif mnem == "movsb":
            stmt.append("c.movsb_1();")
        elif mnem == "stosd":
            stmt.append("c.stosd_1();")
        elif mnem == "stosw":
            stmt.append("c.stosw_1();")
        elif mnem == "stosb":
            stmt.append("c.stosb_1();")
        elif mnem == "rep movsd":
            stmt.append("c.rep_movsd();")
        elif mnem == "rep movsw":
            stmt.append("c.rep_movsw();")
        elif mnem == "rep movsb":
            stmt.append("c.rep_movsb();")
        elif mnem == "rep stosd":
            stmt.append("c.rep_stosd();")
        elif mnem == "rep stosw":
            stmt.append("c.rep_stosw();")
        elif mnem == "rep stosb":
            stmt.append("c.rep_stosb();")
        elif mnem == "repne scasb":
            stmt.append("c.repne_scasb();")
        elif mnem == "repe cmpsb":
            stmt.append("c.repe_cmpsb();")
        elif mnem == "call" and len(parts) == 1:
            tgt = parse_imm(parts[0])
            if tgt == 0x00573528:
                stmt.append("c.ftol();")
                delta = -1
            elif tgt is not None:
                needs_fpu_zero.add(addr)
                stmt.append(f"__CALL_DIRECT__{tgt:08X}__{addr + sz:08X}__")
            else:
                o0 = operand_info(parts[0])
                if not o0 or o0[1] != 32:
                    return None
                needs_fpu_zero.add(addr)
                stmt.append(f"{{ uint32_t _tgt = {read_op(o0, 32)}; c.push32(0x{addr + sz:08X}u); c.call_va(_tgt); }}")
        elif mnem == "jmp" and len(parts) == 1:
            if addr in tail_calls:
                tgt = tail_calls[addr]
                needs_fpu_zero.add(addr)
                stmt.append(f"__TAIL_DIRECT__{tgt:08X}__")
            elif addr in switch_tables:
                addr_expr, sw_tgts = switch_tables[addr]
                cases = " ".join(f"case 0x{t:08X}u: goto L_{t:08X};" for t in sw_tgts)
                stmt.append(f"{{ uint32_t _jt = c.r32({addr_expr}); switch (_jt) {{ {cases} default: c.call_va(_jt); return; }} }}")
            elif addr in indirect_tail_jmps:
                o0 = operand_info(parts[0])
                needs_fpu_zero.add(addr)
                stmt.append(f"{{ uint32_t _jt = {read_op(o0, 32)}; c.call_va(_jt); return; }}")
            else:
                tgt = parse_imm(parts[0])
                stmt.append(f"goto L_{tgt:08X};")
        elif mnem in JCC_COND and len(parts) == 1:
            tgt = parse_imm(parts[0])
            stmt.append(f"if ({JCC_COND[mnem]}) goto L_{tgt:08X};")
        elif mnem == "jecxz" and len(parts) == 1:
            tgt = parse_imm(parts[0])
            stmt.append(f"if (c.ecx == 0) goto L_{tgt:08X};")
        elif mnem == "loop" and len(parts) == 1:
            tgt = parse_imm(parts[0])
            stmt.append(f"if (--c.ecx != 0) goto L_{tgt:08X};")
        elif mnem == "loope" and len(parts) == 1:
            tgt = parse_imm(parts[0])
            stmt.append(f"if (--c.ecx != 0 && c.zf) goto L_{tgt:08X};")
        elif mnem == "loopne" and len(parts) == 1:
            tgt = parse_imm(parts[0])
            stmt.append(f"if (--c.ecx != 0 && !c.zf) goto L_{tgt:08X};")
        elif mnem in SETCC_COND and len(parts) == 1:
            o0 = operand_info(parts[0])
            if not o0 or o0[1] != 8:
                return None
            w = write_op(o0, f"({SETCC_COND[mnem]} ? 1u : 0u)")
            if not w:
                return None
            stmt.append(w)
        elif mnem in CMOVCC_COND and len(parts) == 2:
            o0, o1 = operand_info(parts[0]), operand_info(parts[1])
            if not o0 or not o1 or o0[0] not in ("r32", "r16"):
                return None
            w = write_op(o0, read_op(o1, o0[1]))
            if not w:
                return None
            stmt.append(f"if ({CMOVCC_COND[mnem]}) {{ {w} }}")
        elif mnem == "push" and len(parts) == 1:
            o0 = operand_info(parts[0])
            if not o0 or o0[1] not in (16, 32):
                return None
            if o0[1] == 16 and o0[0] != "imm":
                stmt.append(f"c.push16({read_op(o0, 16)});")
            else:
                stmt.append(f"c.push32({read_op(o0, 32)});")
        elif mnem == "pop" and len(parts) == 1:
            o0 = operand_info(parts[0])
            if not o0 or o0[1] not in (16, 32):
                return None
            if o0[1] == 16:
                w = write_op(o0, "_pv")
                if not w:
                    return None
                stmt.append(f"{{ uint16_t _pv = c.pop16(); {w} }}")
            else:
                w = write_op(o0, "_pv")
                if not w:
                    return None
                stmt.append(f"{{ uint32_t _pv = c.pop32(); {w} }}")
        elif mnem == "xchg" and len(parts) == 2:
            o0, o1 = operand_info(parts[0]), operand_info(parts[1])
            if not o0 or not o1 or o0[1] != o1[1]:
                return None
            w0 = write_op(o0, "_t1")
            w1 = write_op(o1, "_t0")
            if not w0 or not w1:
                return None
            stmt.append(f"{{ uint32_t _t0 = {read_op(o0)}, _t1 = {read_op(o1)}; {w0} {w1} }}")
        elif mnem == "xadd" and len(parts) == 2:
            o0, o1 = operand_info(parts[0]), operand_info(parts[1])
            if not o0 or not o1 or o0[1] != o1[1] or o0[1] not in (8, 16, 32):
                return None
            w0 = write_op(o0, "_sum")
            w1 = write_op(o1, "_old")
            if not w0 or not w1:
                return None
            stmt.append(f"{{ auto _old = {read_op(o0)}; auto _sum = c.add{o0[1]}(_old, {read_op(o1)}); {w0} {w1} }}")
        elif mnem == "bswap" and len(parts) == 1:
            o0 = operand_info(parts[0])
            if not o0 or o0[0] != "r32":
                return None
            stmt.append(f"{o0[2]} = __builtin_bswap32({o0[2]});")
        elif mnem in ("bsf", "bsr") and len(parts) == 2:
            o0, o1 = operand_info(parts[0]), operand_info(parts[1])
            if not o0 or not o1 or o0[0] != "r32":
                return None
            stmt.append(f"{{ uint32_t _r = c.{mnem}32({read_op(o1, 32)}); if (!c.zf) {o0[2]} = _r; }}")
        elif mnem in ("bt", "bts", "btr", "btc") and len(parts) == 2:
            o0, o1 = operand_info(parts[0]), operand_info(parts[1])
            if not o0 or not o1 or o0[1] != 32:
                return None
            if o0[0] == "r32":
                stmt.append(f"{{ uint32_t _bi = ({read_op(o1, 32)}) & 31u; c.cf = (({o0[2]} >> _bi) & 1u) != 0;")
                if mnem == "bts": stmt[-1] += f" {o0[2]} |= (1u << _bi);"
                elif mnem == "btr": stmt[-1] += f" {o0[2]} &= ~(1u << _bi);"
                elif mnem == "btc": stmt[-1] += f" {o0[2]} ^= (1u << _bi);"
                stmt[-1] += " }"
            elif o0[0] == "mem":
                stmt.append(f"{{ int32_t _bit = int32_t({read_op(o1, 32)}); uint32_t _ma = ({o0[2]}) + uint32_t((_bit >> 5) * 4); uint32_t _bi = uint32_t(_bit) & 31u; uint32_t _mv = c.r32(_ma); c.cf = ((_mv >> _bi) & 1u) != 0;")
                if mnem == "bts": stmt[-1] += " c.w32(_ma, _mv | (1u << _bi));"
                elif mnem == "btr": stmt[-1] += " c.w32(_ma, _mv & ~(1u << _bi));"
                elif mnem == "btc": stmt[-1] += " c.w32(_ma, _mv ^ (1u << _bi));"
                stmt[-1] += " }"
            else:
                return None
        elif mnem == "lea" and len(parts) == 2:
            o0, o1 = operand_info(parts[0]), operand_info(parts[1])
            if not o0 or not o1 or o0[0] != "r32" or o1[0] not in ("lea", "mem"):
                return None
            stmt.append(f"{o0[2]} = {o1[2]};")
        elif mnem == "mov" and len(parts) == 2:
            o0, o1 = operand_info(parts[0]), operand_info(parts[1])
            if not o0 or not o1 or o0[1] == 64:
                return None
            w = write_op(o0, read_op(o1, o0[1]))
            if not w:
                return None
            stmt.append(w)
        elif mnem == "movzx" and len(parts) == 2:
            o0, o1 = operand_info(parts[0]), operand_info(parts[1])
            if not o0 or not o1:
                return None
            w = write_op(o0, f"uint32_t({read_op(o1)})")
            if not w:
                return None
            stmt.append(w)
        elif mnem == "movsx" and len(parts) == 2:
            o0, o1 = operand_info(parts[0]), operand_info(parts[1])
            if not o0 or not o1:
                return None
            cast = "int8_t" if o1[1] == 8 else "int16_t"
            w = write_op(o0, f"uint32_t(int32_t({cast}({read_op(o1)})))")
            if not w:
                return None
            stmt.append(w)
        elif mnem in ("add", "adc", "sub", "sbb", "and", "or", "xor", "cmp", "test") and len(parts) == 2:
            o0, o1 = operand_info(parts[0]), operand_info(parts[1])
            if not o0 or not o1 or o0[1] not in (8, 16, 32):
                return None
            sz_b = o0[1]
            a = read_op(o0, sz_b)
            b = read_op(o1, sz_b)
            if mnem == "add": w = write_op(o0, f"c.add{sz_b}({a}, {b})")
            elif mnem == "adc": w = write_op(o0, f"c.adc{sz_b}({a}, {b})")
            elif mnem == "sub": w = write_op(o0, f"c.sub{sz_b}({a}, {b})")
            elif mnem == "sbb": w = write_op(o0, f"c.sbb{sz_b}({a}, {b})")
            elif mnem == "cmp": w = f"(void)c.sub{sz_b}({a}, {b});"
            elif mnem == "test": w = f"(void)c.logic{sz_b}({a} & {b});"
            elif mnem == "and": w = write_op(o0, f"c.logic{sz_b}({a} & {b})")
            elif mnem == "or": w = write_op(o0, f"c.logic{sz_b}({a} | {b})")
            elif mnem == "xor": w = write_op(o0, f"c.logic{sz_b}({a} ^ {b})")
            if not w:
                return None
            stmt.append(w)
        elif mnem in ("inc", "dec", "not", "neg") and len(parts) == 1:
            o0 = operand_info(parts[0])
            if not o0 or o0[1] not in (8, 16, 32):
                return None
            sz_b = o0[1]
            a = read_op(o0, sz_b)
            if mnem == "inc": w = write_op(o0, f"c.inc{sz_b}({a})")
            elif mnem == "dec": w = write_op(o0, f"c.dec{sz_b}({a})")
            elif mnem == "not": w = write_op(o0, f"~({a})")
            elif mnem == "neg": w = write_op(o0, f"c.sub{sz_b}(0, {a})")
            if not w:
                return None
            stmt.append(w)
        elif mnem in ("shl", "sal", "shr", "sar", "rol", "ror", "rcl", "rcr") and len(parts) == 2:
            o0, o1 = operand_info(parts[0]), operand_info(parts[1])
            if not o0 or not o1:
                return None
            if mnem in ("rol", "ror") and o0[1] not in (8, 32):
                return None
            if mnem in ("rcl", "rcr") and o0[1] not in (8, 16, 32):
                return None
            if o0[1] not in (8, 16, 32):
                return None
            op_fn = "shl" if mnem in ("shl", "sal") else mnem
            w = write_op(o0, f"c.{op_fn}{o0[1]}({read_op(o0)}, {read_op(o1, 8)})")
            if not w:
                return None
            stmt.append(w)
        elif mnem in ("shld", "shrd") and len(parts) == 3:
            o0, o1, o2 = operand_info(parts[0]), operand_info(parts[1]), operand_info(parts[2])
            if not o0 or not o1 or not o2 or o0[1] != 32:
                return None
            w = write_op(o0, f"c.{mnem}32({read_op(o0, 32)}, {read_op(o1, 32)}, {read_op(o2, 8)})")
            if not w:
                return None
            stmt.append(w)
        elif mnem == "mul" and len(parts) == 1:
            o0 = operand_info(parts[0])
            if not o0 or o0[1] not in (8, 16, 32):
                return None
            stmt.append(f"c.mul{o0[1]}({read_op(o0, o0[1])});")
        elif mnem == "div" and len(parts) == 1:
            o0 = operand_info(parts[0])
            if not o0 or o0[1] != 32:
                return None
            stmt.append(f"c.div32({read_op(o0, 32)});")
        elif mnem == "idiv" and len(parts) == 1:
            o0 = operand_info(parts[0])
            if not o0 or o0[1] != 32:
                return None
            stmt.append(f"c.idiv32({read_op(o0, 32)});")
        elif mnem == "imul":
            if len(parts) == 1:
                o0 = operand_info(parts[0])
                if not o0 or o0[1] != 32:
                    return None
                stmt.append(f"c.imul1_32({read_op(o0, 32)});")
            elif len(parts) == 2:
                o0, o1 = operand_info(parts[0]), operand_info(parts[1])
                if not o0 or not o1 or o0[0] not in ("r32", "r16"):
                    return None
                if o0[0] == "r32":
                    stmt.append(f"{o0[2]} = uint32_t(int32_t({o0[2]}) * int32_t({read_op(o1, 32)}));")
                else:
                    stmt.append(write_op(o0, f"uint16_t(int16_t({read_op(o0, 16)}) * int16_t({read_op(o1, 16)}))"))
            elif len(parts) == 3:
                o0, o1, o2 = operand_info(parts[0]), operand_info(parts[1]), operand_info(parts[2])
                if not o0 or not o1 or not o2 or o0[0] not in ("r32", "r16"):
                    return None
                if o0[0] == "r32":
                    stmt.append(f"{o0[2]} = uint32_t(int32_t({read_op(o1, 32)}) * int32_t({read_op(o2, 32)}));")
                else:
                    stmt.append(write_op(o0, f"uint16_t(int16_t({read_op(o1, 16)}) * int16_t({read_op(o2, 16)}))"))
            else:
                return None
        # --- Full x87 FPU instruction set ---
        elif mnem == "fldz":
            stmt.append("c.fpush(0.0);"); delta = +1
        elif mnem == "fld1":
            stmt.append("c.fpush(1.0);"); delta = +1
        elif mnem == "fldpi":
            stmt.append("c.fpush(3.14159265358979323846);"); delta = +1
        elif mnem == "fldl2e":
            stmt.append("c.fpush(1.44269504088896340736);"); delta = +1
        elif mnem == "fldl2t":
            stmt.append("c.fpush(3.32192809488736234787);"); delta = +1
        elif mnem == "fldlg2":
            stmt.append("c.fpush(0.30102999566398119521);"); delta = +1
        elif mnem == "fldln2":
            stmt.append("c.fpush(0.69314718055994530942);"); delta = +1
        elif mnem == "fld" and len(parts) == 1:
            st = parse_st_reg(parts[0])
            if st is not None:
                stmt.append(f"{{ double _v = c.fst({st}); c.fpush(_v); }}"); delta = +1
            else:
                r = fpu_mem_read(operand_info(parts[0]))
                if not r:
                    return None
                stmt.append(f"c.fpush({r});"); delta = +1
        elif mnem == "fild" and len(parts) == 1:
            r = fpu_int_read(operand_info(parts[0]))
            if not r:
                return None
            stmt.append(f"c.fpush({r});"); delta = +1
        elif mnem in ("fst", "fstp") and len(parts) == 1:
            pop = (mnem == "fstp")
            st = parse_st_reg(parts[0])
            if st is not None:
                if pop:
                    stmt.append(f"{{ double _v = c.fst(0); c.fst({st}) = _v; (void)c.fpop(); }}"); delta = -1
                else:
                    stmt.append(f"c.fst({st}) = c.fst(0);")
            else:
                oi = operand_info(parts[0])
                if not oi or oi[0] != "mem" or oi[1] not in (32, 64, 80):
                    return None
                src_v = "c.fpop()" if pop else "c.fst(0)"
                if oi[1] == 32:
                    stmt.append(f"c.wf32({oi[2]}, float({src_v}));")
                elif oi[1] == 64:
                    stmt.append(f"c.wf64({oi[2]}, {src_v});")
                else:
                    stmt.append(f"c.wf80({oi[2]}, {src_v});")
                if pop:
                    delta = -1
        elif mnem in ("fist", "fistp") and len(parts) == 1:
            pop = (mnem == "fistp")
            oi = operand_info(parts[0])
            if not oi or oi[0] != "mem" or oi[1] not in (16, 32, 64):
                return None
            src_v = "c.fpop()" if pop else "c.fst(0)"
            if oi[1] == 32:
                stmt.append(f"c.w32({oi[2]}, uint32_t(int32_t(c.frnd_int({src_v}))));")
            elif oi[1] == 16:
                stmt.append(f"c.w16({oi[2]}, uint16_t(int16_t(c.frnd_int({src_v}))));")
            else:
                stmt.append(f"c.w64({oi[2]}, uint64_t(c.frnd_int({src_v})));")
            if pop:
                delta = -1
        elif mnem == "fchs":
            stmt.append("c.fst(0) = -c.fst(0);")
        elif mnem == "fabs":
            stmt.append("c.fst(0) = std::fabs(c.fst(0));")
        elif mnem == "fsqrt":
            stmt.append("c.fst(0) = std::sqrt(c.fst(0));")
        elif mnem == "fsin":
            stmt.append("c.fst(0) = std::sin(c.fst(0));")
        elif mnem == "fcos":
            stmt.append("c.fst(0) = std::cos(c.fst(0));")
        elif mnem == "fsincos":
            stmt.append("{ double _x = c.fst(0); c.fst(0) = std::sin(_x); c.fpush(std::cos(_x)); }"); delta = +1
        elif mnem == "fptan":
            stmt.append("c.fst(0) = std::tan(c.fst(0)); c.fpush(1.0);"); delta = +1
        elif mnem == "fpatan":
            stmt.append("{ double _x = c.fpop(); c.fst(0) = std::atan2(c.fst(0), _x); }"); delta = -1
        elif mnem == "frndint":
            stmt.append("c.fst(0) = double(c.frnd_int(c.fst(0)));")
        elif mnem == "fscale":
            stmt.append("c.fst(0) = std::ldexp(c.fst(0), int(std::trunc(c.fst(1))));")
        elif mnem == "f2xm1":
            stmt.append("c.fst(0) = std::exp2(c.fst(0)) - 1.0;")
        elif mnem == "fyl2x":
            stmt.append("{ double _x = c.fpop(); c.fst(0) = c.fst(0) * std::log2(_x); }"); delta = -1
        elif mnem == "fyl2xp1":
            stmt.append("{ double _x = c.fpop(); c.fst(0) = c.fst(0) * std::log2(_x + 1.0); }"); delta = -1
        elif mnem == "fprem" or mnem == "fprem1":
            stmt.append("c.fst(0) = std::fmod(c.fst(0), c.fst(1)); c.fsw &= ~0x0400u;")
        elif mnem == "ffree" and len(parts) == 1:
            st = parse_st_reg(parts[0])
            if st is None:
                return None
            stmt.append(f"c.ffree_reg({st});")
        elif mnem == "fincstp":
            stmt.append("c.ftop = (c.ftop + 1) & 7;"); fpu_exact = False
        elif mnem == "fdecstp":
            stmt.append("c.ftop = (c.ftop - 1) & 7;"); fpu_exact = False
        elif mnem == "fxch":
            st = parse_st_reg(parts[0]) if len(parts) == 1 else 1
            if st is None:
                return None
            stmt.append(f"{{ double _t = c.fst(0); c.fst(0) = c.fst({st}); c.fst({st}) = _t; }}")
        elif mnem in FCMOV_COND and len(parts) == 2:
            st0 = parse_st_reg(parts[0])
            st1 = parse_st_reg(parts[1])
            if st0 != 0 or st1 is None:
                return None
            stmt.append(f"if ({FCMOV_COND[mnem]}) c.fst(0) = c.fst({st1});")
        elif mnem in ("fadd", "fsub", "fsubr", "fmul", "fdiv", "fdivr",
                      "faddp", "fsubp", "fsubrp", "fmulp", "fdivp", "fdivrp"):
            pop = mnem.endswith("p")
            base_op = mnem[:-1] if pop else mnem
            if len(parts) == 0 and pop:
                parts = ["st(1)", "st(0)"]
            elif len(parts) == 1 and pop:
                parts = [parts[0], "st(0)"]
            elif len(parts) == 1 and parse_st_reg(parts[0]) is not None:
                # 1-operand non-popping x87 register form (e.g. "fmul st(1)" -> st(0) = st(0) * st(1))
                parts = ["st(0)", parts[0]]
            if len(parts) == 1:
                r = fpu_mem_read(operand_info(parts[0]))
                if not r:
                    return None
                if base_op == "fadd": stmt.append(f"c.fst(0) += {r};")
                elif base_op == "fmul": stmt.append(f"c.fst(0) *= {r};")
                elif base_op == "fsub": stmt.append(f"c.fst(0) -= {r};")
                elif base_op == "fsubr": stmt.append(f"c.fst(0) = ({r}) - c.fst(0);")
                elif base_op == "fdiv": stmt.append(f"c.fst(0) /= {r};")
                elif base_op == "fdivr": stmt.append(f"c.fst(0) = ({r}) / c.fst(0);")
            elif len(parts) == 2:
                d_st = parse_st_reg(parts[0])
                s_st = parse_st_reg(parts[1])
                if d_st is None or s_st is None:
                    return None
                if base_op == "fadd": stmt.append(f"c.fst({d_st}) = c.fst({d_st}) + c.fst({s_st});")
                elif base_op == "fmul": stmt.append(f"c.fst({d_st}) = c.fst({d_st}) * c.fst({s_st});")
                elif base_op == "fsub": stmt.append(f"c.fst({d_st}) = c.fst({d_st}) - c.fst({s_st});")
                elif base_op == "fsubr": stmt.append(f"c.fst({d_st}) = c.fst({s_st}) - c.fst({d_st});")
                elif base_op == "fdiv": stmt.append(f"c.fst({d_st}) = c.fst({d_st}) / c.fst({s_st});")
                elif base_op == "fdivr": stmt.append(f"c.fst({d_st}) = c.fst({s_st}) / c.fst({d_st});")
                if pop:
                    stmt.append("(void)c.fpop();")
                    delta = -1
            else:
                return None
        elif mnem in ("fiadd", "fisub", "fisubr", "fimul", "fidiv", "fidivr") and len(parts) == 1:
            r = fpu_int_read(operand_info(parts[0]))
            if not r:
                return None
            if mnem == "fiadd": stmt.append(f"c.fst(0) += {r};")
            elif mnem == "fimul": stmt.append(f"c.fst(0) *= {r};")
            elif mnem == "fisub": stmt.append(f"c.fst(0) -= {r};")
            elif mnem == "fisubr": stmt.append(f"c.fst(0) = ({r}) - c.fst(0);")
            elif mnem == "fidiv": stmt.append(f"c.fst(0) /= {r};")
            elif mnem == "fidivr": stmt.append(f"c.fst(0) = ({r}) / c.fst(0);")
        elif mnem == "ftst":
            stmt.append("c.fcom(c.fst(0), 0.0);")
        elif mnem in ("fcom", "fcomp", "fucom", "fucomp"):
            pop = mnem.endswith("p")
            if len(parts) == 0:
                rhs = "c.fst(1)"
            else:
                st = parse_st_reg(parts[0])
                rhs = f"c.fst({st})" if st is not None else fpu_mem_read(operand_info(parts[0]))
            if not rhs:
                return None
            stmt.append(f"c.fcom(c.fst(0), {rhs});")
            if pop:
                stmt.append("(void)c.fpop();")
                delta = -1
        elif mnem in ("ficom", "ficomp") and len(parts) == 1:
            r = fpu_int_read(operand_info(parts[0]))
            if not r:
                return None
            stmt.append(f"c.fcom(c.fst(0), {r});")
            if mnem == "ficomp":
                stmt.append("(void)c.fpop();")
                delta = -1
        elif mnem in ("fcompp", "fucompp"):
            stmt.append("c.fcom(c.fst(0), c.fst(1)); (void)c.fpop(); (void)c.fpop();")
            delta = -2
        elif mnem in ("fcomi", "fcomip", "fucomi", "fucomip"):
            pop = mnem.endswith("p")
            st = parse_st_reg(parts[1]) if len(parts) == 2 else (parse_st_reg(parts[0]) if len(parts) == 1 else 1)
            if st is None:
                return None
            stmt.append(f"c.fcomi(c.fst(0), c.fst({st}));")
            if pop:
                stmt.append("(void)c.fpop();")
                delta = -1
        elif mnem in ("fnstsw", "fstsw") and len(parts) == 1:
            if parts[0] == "ax":
                stmt.append("c.eax = (c.eax & 0xFFFF0000u) | c.get_fsw();")
            else:
                oi = operand_info(parts[0])
                if not oi or oi[0] != "mem" or oi[1] != 16:
                    return None
                stmt.append(f"c.w16({oi[2]}, c.get_fsw());")
        elif mnem in ("fnstcw", "fstcw") and len(parts) == 1:
            oi = operand_info(parts[0])
            if not oi or oi[0] != "mem" or oi[1] != 16:
                return None
            stmt.append(f"c.w16({oi[2]}, c.fcw);")
        elif mnem == "fldcw" and len(parts) == 1:
            oi = operand_info(parts[0])
            if not oi or oi[0] != "mem" or oi[1] != 16:
                return None
            stmt.append(f"c.fcw = c.r16({oi[2]});")
        else:
            return None

        code_by_addr[addr] = stmt
        fpu_delta[addr] = delta

    # Determine if function is Tier-1 candidate (strict FPU balance == 0, >= 5 bytes, no indirects)
    is_tier1_local = (not has_indirect_or_ext) and fpu_exact
    if is_tier1_local:
        depth_in = {start_va: 0}
        q = [start_va]
        while q:
            a = q.pop()
            d = depth_in[a]
            if a in needs_fpu_zero and d != 0:
                is_tier1_local = False
                break
            d_out = d + fpu_delta[a]
            if d_out < 0 or d_out > 8:
                is_tier1_local = False
                break
            for nxt in succs[a]:
                if nxt in depth_in:
                    if depth_in[nxt] != d_out:
                        is_tier1_local = False
                        break
                else:
                    depth_in[nxt] = d_out
                    q.append(nxt)
            if not is_tier1_local:
                break

    if is_tier1_local:
        end_va = max(a + s for a, s, _, _ in insns.values())
        pad = end_va
        while pad < text_end and data[pad - 0x00400000] in (0x90, 0xCC):
            pad += 1
        if (pad - start_va) < 5:
            is_tier1_local = False

    lines = [f"void fn_{start_va:08X}(CpuCtx& c) {{"]
    for addr in sorted(insns.keys()):
        if addr in labels:
            lines.append(f"L_{addr:08X}:")
        for s in code_by_addr[addr]:
            lines.append("    " + s)
    lines.append("}")
    return ("\n".join(lines), len(insns), direct_callees, is_tier1_local)


def scan_hooked_addresses(native_dir: str):
    hooked = set(SKIP_HOOKED)
    if not native_dir or not os.path.isdir(native_dir):
        return hooked
    for ext in ("*.cpp", "*.h"):
        for path in glob.glob(os.path.join(native_dir, "**", ext), recursive=True):
            base = os.path.basename(path)
            if base.startswith("rf_recomp_gen_") or base == "rf_recomp_table.cpp":
                continue
            with open(path, "r", encoding="utf-8", errors="ignore") as f:
                for m in re.findall(r"hook_guest_address\(\s*0x([0-9A-Fa-f]+)u", f.read()):
                    hooked.add(int(m, 16))
    return hooked


def main():
    repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    parser = argparse.ArgumentParser(
        description="Red Faction v1.20 x86-32 -> C++20 Static AOT Recompiler (Pure AOT, zero-Unicorn)"
    )
    parser.add_argument(
        "--exe",
        default=os.path.join(repo_root, "game_data", "RF.exe"),
        help="Path to Red Faction PC v1.20 RF.exe",
    )
    parser.add_argument(
        "--out",
        default=os.path.join(repo_root, "native", "recomp"),
        help="Output directory for generated C++ shards and dispatch table",
    )
    parser.add_argument(
        "--native-dir",
        default=os.path.join(repo_root, "native"),
        help="Path to native/ runtime directory (scanned for hook_guest_address overrides)",
    )
    parser.add_argument(
        "--skip-hash-check",
        action="store_true",
        help="Allow running against a non-standard RF.exe binary (advanced/modding use)",
    )
    args = parser.parse_args()

    exe = os.path.abspath(args.exe)
    out_dir = os.path.abspath(args.out)
    native_dir = os.path.abspath(args.native_dir)

    if not os.path.isfile(exe):
        sys.exit(f"ERROR: RF.exe not found at: {exe}\nPass --exe /path/to/RF.exe (Red Faction PC v1.20).")

    with open(exe, "rb") as f:
        sha256 = hashlib.sha256(f.read()).hexdigest().lower()
    if sha256 != EXPECTED_RF120_SHA256:
        if not args.skip_hash_check:
            sys.exit(
                f"ERROR: RF.exe SHA-256 mismatch!\n"
                f"  Expected (Red Faction v1.20): {EXPECTED_RF120_SHA256}\n"
                f"  Got:                          {sha256}\n"
                f"Make sure you are using Red Faction PC v1.20 (Steam/GOG/retail patched to 1.20), "
                f"or pass --skip-hash-check to override."
            )
        print(f"WARNING: Proceeding with non-standard RF.exe SHA-256: {sha256}")
    else:
        print(f"Verified Red Faction v1.20 RF.exe (SHA-256: {sha256})")

    os.makedirs(out_dir, exist_ok=True)
    pe = PeImage(exe)
    raw_data, text_va, text_size = load_rf_text(exe)
    # Apply standard compatibility patches BEFORE lifting so AOT ARM64 code matches patched guest RAM!
    buf = bytearray(raw_data)
    buf[0x004B31B6 - 0x00400000] = 0xEB                          # No-CD drive check
    buf[0x004B208A - 0x00400000] = 0xEB                          # Skip intro bik
    buf[0x004B24FD - 0x00400000] = 0xEB                          # Skip intro bik
    struct.pack_into("<I", buf, 0x0056A28C + 1 - 0x00400000, 0)  # Heap crash fix
    data = bytes(buf)
    text_end = text_va + text_size
    cs = CapstoneX86()

    hooked_set = scan_hooked_addresses(native_dir)
    SKIP_HOOKED.update(hooked_set)

    # 1. Discover all direct CALL rel32 targets in .text
    text = data[0x1000:0x1000 + text_size]
    call_targets = {}
    i = 0
    while i < len(text) - 5:
        if text[i] == 0xE8:
            rel = struct.unpack_from("<i", text, i + 1)[0]
            tgt = text_va + i + 5 + rel
            if text_va <= tgt < text_end:
                call_targets[tgt] = call_targets.get(tgt, 0) + 1
        i += 1

    # Always include PE entry point (WinMainCRTStartup), WinMain, _fpinit, and _cinit static constructors
    call_targets[0x005760C3] = max(call_targets.get(0x005760C3, 0), 100)
    call_targets[0x004B2E50] = max(call_targets.get(0x004B2E50, 0), 100)
    fpinit = pe.read_u32(0x005AC0E4)
    if fpinit and text_va <= fpinit < text_end:
        call_targets[fpinit] = max(call_targets.get(fpinit, 0), 10)
    for _s, _e in ((0x00593B34, 0x00593B48), (0x00593000, 0x00593B30)):
        for _va in range(_s, _e, 4):
            _p = pe.read_u32(_va)
            if _p and text_va <= _p < text_end:
                call_targets[_p] = max(call_targets.get(_p, 0), 10)

    # 2. Discover vtable / function-pointer targets in .rdata and .data (including post-ret/ret N)
    for sec_name, sva, vsize, roff, rsize in pe.sections:
        if sec_name not in (".rdata", ".data"):
            continue
        lim = min(vsize, rsize)
        for off in range(0, lim - 3, 4):
            val = struct.unpack_from("<I", data, roff + off)[0]
            if text_va <= val < text_end and val not in call_targets:
                foff = val - 0x00400000
                prev1 = data[foff - 1] if foff > 0x1000 else 0xCC
                prev3 = data[foff - 3] if foff >= 0x1003 else 0
                b0 = data[foff]
                b1 = data[foff + 1] if foff + 1 < len(data) else 0
                is_aligned = (val & 0xF) == 0 or prev1 in (0x90, 0xCC, 0xC3) or (prev3 == 0xC2 and prev1 == 0x00)
                is_prologue = (
                    (b0 == 0x55 and b1 == 0x8B) or
                    (b0 == 0x83 and b1 == 0xEC) or
                    (b0 == 0x81 and b1 == 0xEC) or
                    (b0 in (0x53, 0x56, 0x57, 0xA1, 0x8B, 0x33, 0x6A, 0x68, 0xD9, 0xC3, 0xC2))
                )
                if is_aligned and (is_prologue or prev1 in (0x90, 0xCC, 0xC3) or (prev3 == 0xC2 and prev1 == 0x00)):
                    call_targets[val] = 1

    # 3. Discover 16-byte-aligned functions & callback targets inside .text (after nop/int3/ret/ret N)
    for va in range((text_va + 15) & ~15, text_end - 4, 16):
        if va in call_targets:
            continue
        foff = va - 0x00400000
        prev1 = data[foff - 1]
        prev3 = data[foff - 3] if foff >= 0x1003 else 0
        if prev1 not in (0x90, 0xCC, 0xC3) and not (prev3 == 0xC2 and prev1 == 0x00):
            continue
        b0 = data[foff]
        if b0 not in (0x90, 0xCC, 0x00):
            call_targets[va] = 1

    # Always include known hot callbacks/timers
    for extra_va in (0x00504B91, 0x00501CA0, 0x0043F120, 0x0054DA10, 0x005094F0, 0x00508B70):
        call_targets[extra_va] = max(call_targets.get(extra_va, 0), 10)

    all_func_starts = set(call_targets.keys()) | hooked_set
    candidates = [t for t, _ in sorted(call_targets.items(), key=lambda kv: -kv[1]) if t not in hooked_set]
    print(f"Initial candidate functions discovered: {len(candidates)} (excluding {len(hooked_set)} hooked)")

    # Pass 1: Lift all initial candidates
    lifted_raw = {}  # va -> (refs, n_insns, code_tmpl, direct_callees)
    seen = set(hooked_set)
    for tgt in candidates:
        seen.add(tgt)
        res = lift_function_v3(cs, pe, data, tgt, text_va, text_end, all_func_starts)
        if res is not None:
            code_tmpl, n_insns, direct_callees, _ = res
            lifted_raw[tgt] = (call_targets.get(tgt, 1), n_insns, code_tmpl, direct_callees)

    # Pass 2: Fixpoint closure over direct callees and imm32 callback pointers (both hex and decimal) in lifted code
    cb_hex_pat = re.compile(r"(?:c\.push32\(|=\s*|c\.w32\([^,]+,\s*)\(?0x0*([45][0-9A-Fa-f]{5})u")
    cb_dec_pat = re.compile(r"(?:c\.push32\(|=\s*|c\.w32\([^,]+,\s*)\(?([45][0-9]{6})u\b")
    call_placeholder_pat = re.compile(r"__(?:CALL|TAIL)_DIRECT__([0-9A-F]{8})__")

    def extract_new_seeds(code_tmpl: str, direct_callees):
        found = set()
        for cal in direct_callees:
            if text_va <= cal < text_end and cal not in seen:
                found.add(cal)
        for m in call_placeholder_pat.findall(code_tmpl):
            va = int(m, 16)
            if text_va <= va < text_end and va not in seen:
                found.add(va)
        for line in code_tmpl.splitlines():
            if "__CALL_DIRECT__" in line or "__TAIL_DIRECT__" in line or "L_00" in line or "c.r32(" in line:
                continue
            for m in cb_hex_pat.findall(line):
                va = int(m, 16)
                if text_va <= va < text_end and va not in seen:
                    found.add(va)
            for m in cb_dec_pat.findall(line):
                va = int(m, 10)
                if text_va <= va < text_end and va not in seen:
                    found.add(va)
        return found

    queue = []
    queued = set()
    for va, (_, _, tmpl, callees) in lifted_raw.items():
        for s in extract_new_seeds(tmpl, callees):
            if s not in queued:
                queued.add(s)
                all_func_starts.add(s)
                queue.append(s)

    while queue:
        va = queue.pop(0)
        if va in seen:
            continue
        seen.add(va)
        res = lift_function_v3(cs, pe, data, va, text_va, text_end, all_func_starts)
        if res is not None:
            code_tmpl, n_insns, direct_callees, _ = res
            lifted_raw[va] = (1, n_insns, code_tmpl, direct_callees)
            for s in extract_new_seeds(code_tmpl, direct_callees):
                if s not in seen and s not in queued:
                    queued.add(s)
                    all_func_starts.add(s)
                    queue.append(s)
    cs.close()

    lifted_set = set(lifted_raw.keys())

    # Pass 3: Resolve __CALL_DIRECT__ and __TAIL_DIRECT__ placeholders
    call_re = re.compile(r"__CALL_DIRECT__([0-9A-F]{8})__([0-9A-F]{8})__")
    tail_re = re.compile(r"__TAIL_DIRECT__([0-9A-F]{8})__")

    def resolve_code(tmpl: str) -> str:
        def repl_call(m):
            tgt = int(m.group(1), 16)
            nxt = int(m.group(2), 16)
            if tgt in lifted_set and tgt not in hooked_set:
                return f"c.push32(0x{nxt:08X}u); fn_{tgt:08X}(c);"
            return f"c.push32(0x{nxt:08X}u); c.call_va(0x{tgt:08X}u);"
        def repl_tail(m):
            tgt = int(m.group(1), 16)
            if tgt in lifted_set and tgt not in hooked_set:
                return f"fn_{tgt:08X}(c); return;"
            return f"c.call_va(0x{tgt:08X}u); return;"
        s = call_re.sub(repl_call, tmpl)
        s = tail_re.sub(repl_tail, s)
        return s

    lifted = []
    for va in sorted(lifted_raw.keys()):
        refs, n_insns, tmpl, _ = lifted_raw[va]
        lifted.append((va, refs, n_insns, resolve_code(tmpl)))

    total_insns = sum(x[2] for x in lifted)
    winmain_ok = 0x004B2E50 in lifted_set
    crt_ok = 0x005760C3 in lifted_set
    print(f"Pure AOT Recompiler v4 lifted {len(lifted)} functions ({total_insns} x86-32 insns)")
    print(f"  WinMainCRTStartup (0x005760C3): {crt_ok} | WinMain (0x004B2E50): {winmain_ok}")

    # Emit rf_recomp_decls.h and rf_recomp_extra_decls.h
    decls_path = os.path.join(out_dir, "rf_recomp_decls.h")
    with open(decls_path, "w", encoding="utf-8") as f:
        f.write("// AUTO-GENERATED by tools/rf_recomp.py (v4 Pure AOT)\n#pragma once\n#include \"recomp/rf_recomp_rt.h\"\n\nnamespace rf::recomp {\n\n")
        for va, _, _, _ in lifted:
            f.write(f"void fn_{va:08X}(CpuCtx& c);\n")
        f.write("\n} // namespace rf::recomp\n")

    extra_decls_path = os.path.join(out_dir, "rf_recomp_extra_decls.h")
    with open(extra_decls_path, "w", encoding="utf-8") as f:
        f.write("// AUTO-GENERATED by tools/rf_recomp.py (v4 Pure AOT)\n#pragma once\n#include \"recomp/rf_recomp_decls.h\"\n")

    # Emit 9 balanced shards: rf_recomp_gen_0.cpp .. rf_recomp_gen_7.cpp + rf_recomp_gen_extra.cpp
    shard_names = [f"rf_recomp_gen_{i}.cpp" for i in range(8)] + ["rf_recomp_gen_extra.cpp"]
    num_shards = len(shard_names)
    shards = [[] for _ in range(num_shards)]
    shard_load = [0] * num_shards
    for item in sorted(lifted, key=lambda x: -x[2]):
        idx = min(range(num_shards), key=lambda k: shard_load[k])
        shards[idx].append(item)
        shard_load[idx] += item[2]

    for sidx, sname in enumerate(shard_names):
        spath = os.path.join(out_dir, sname)
        with open(spath, "w", encoding="utf-8") as f:
            f.write(f"// AUTO-GENERATED by tools/rf_recomp.py (v4 Pure AOT shard {sidx + 1}/{num_shards})\n")
            f.write("#include \"recomp/rf_recomp_decls.h\"\n\nnamespace rf::recomp {\n\n")
            for va, refs, n_insns, code in sorted(shards[sidx], key=lambda x: x[0]):
                f.write(f"// 0x{va:08X} ({refs} refs, {n_insns} insns)\n")
                f.write(code + "\n\n")
            f.write("} // namespace rf::recomp\n")

    # Emit rf_recomp_table.cpp (zero-Unicorn pure ARM64 AOT dispatch table)
    tbl_path = os.path.join(out_dir, "rf_recomp_table.cpp")
    with open(tbl_path, "w", encoding="utf-8") as f:
        f.write("// AUTO-GENERATED by tools/rf_recomp.py (v4 Pure AOT dispatch table)\n")
        f.write("#include \"recomp/rf_recomp_extra_decls.h\"\n\nnamespace rf::recomp {\n\n")
        f.write("struct AotEntry { uint32_t va; RecompFn fn; };\n")
        f.write("static constexpr AotEntry kAotTable[] = {\n")
        for va, _, _, _ in lifted:
            f.write(f"    {{ 0x{va:08X}u, &fn_{va:08X} }},\n")
        f.write("};\n\n")
        f.write("void register_aot_recompiled_functions(rf::vm::RfVm& vm) {\n")
        f.write("    size_t reg_dispatch = 0;\n")
        f.write("    for (const auto& e : kAotTable) {\n")
        f.write("        // Never override a native C++ hook (GLES3, Input, HotNative, Audio, debug_error)\n")
        f.write("        if (vm.find_patched_hook(e.va) != 0) continue;\n")
        f.write("        if (e.va >= kTextBase && e.va < kTextBase + kTextSpan) {\n")
        f.write("            g_aot_dispatch[e.va - kTextBase] = e.fn;\n")
        f.write("            reg_dispatch++;\n")
        f.write("        }\n")
        f.write("    }\n")
        f.write(f"    vm.logf(\"AOT Recompiler v4 (zero-Unicorn): registered %zu full-AOT functions ({total_insns} x86 insns)\", reg_dispatch);\n")
        f.write("}\n\n")
        f.write("} // namespace rf::recomp\n")

    print(f"Wrote {num_shards} shards + decls + table in {out_dir}")


if __name__ == "__main__":
    main()
