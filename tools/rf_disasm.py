import ctypes
import ctypes.util
import os
import struct
import sys

CS_ARCH_X86 = 3
CS_MODE_32 = 4


class cs_insn(ctypes.Structure):
    _fields_ = [
        ("id", ctypes.c_uint),
        ("address", ctypes.c_uint64),
        ("size", ctypes.c_uint16),
        ("bytes", ctypes.c_uint8 * 24),
        ("mnemonic", ctypes.c_char * 32),
        ("op_str", ctypes.c_char * 160),
        ("detail", ctypes.c_void_p),
    ]


def _load_capstone_lib():
    # 1. Try installed Python capstone package first (pip install capstone)
    try:
        import capstone  # type: ignore
        pkg_dir = os.path.dirname(capstone.__file__)
        for rel in (
            os.path.join("lib", "capstone.dll"),
            os.path.join("lib", "libcapstone.so"),
            os.path.join("lib", "libcapstone.dylib"),
            "capstone.dll",
            "libcapstone.so",
            "libcapstone.dylib",
        ):
            cand = os.path.join(pkg_dir, rel)
            if os.path.isfile(cand):
                return ctypes.CDLL(cand)
    except Exception:
        pass

    # 2. Try local tools/pylibs/capstone/lib (optional bundled copy)
    here = os.path.dirname(os.path.abspath(__file__))
    for name in ("capstone.dll", "libcapstone.so", "libcapstone.dylib"):
        cand = os.path.join(here, "pylibs", "capstone", "lib", name)
        if os.path.isfile(cand):
            return ctypes.CDLL(cand)

    # 3. Try system library search path / CAPSTONE_LIB env var
    env_lib = os.environ.get("CAPSTONE_LIB")
    if env_lib and os.path.isfile(env_lib):
        return ctypes.CDLL(env_lib)

    found = ctypes.util.find_library("capstone")
    if found:
        return ctypes.CDLL(found)

    raise RuntimeError(
        "Capstone shared library not found. Install it with `pip install capstone` "
        "or set CAPSTONE_LIB to the path of capstone.dll / libcapstone.so."
    )


class CapstoneX86:
    def __init__(self):
        self.lib = _load_capstone_lib()
        self.lib.cs_open.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.POINTER(ctypes.c_size_t)]
        self.lib.cs_open.restype = ctypes.c_int
        self.lib.cs_disasm.argtypes = [
            ctypes.c_size_t, ctypes.c_char_p, ctypes.c_size_t,
            ctypes.c_uint64, ctypes.c_size_t, ctypes.POINTER(ctypes.POINTER(cs_insn))
        ]
        self.lib.cs_disasm.restype = ctypes.c_size_t
        self.lib.cs_free.argtypes = [ctypes.POINTER(cs_insn), ctypes.c_size_t]
        self.lib.cs_close.argtypes = [ctypes.POINTER(ctypes.c_size_t)]
        self.handle = ctypes.c_size_t(0)
        rc = self.lib.cs_open(CS_ARCH_X86, CS_MODE_32, ctypes.byref(self.handle))
        if rc != 0:
            raise RuntimeError(f"cs_open failed: {rc}")

    def disasm(self, code: bytes, base_va: int, count: int = 0):
        ptr = ctypes.POINTER(cs_insn)()
        n = self.lib.cs_disasm(self.handle, code, len(code), base_va, count, ctypes.byref(ptr))
        out = []
        for i in range(n):
            ins = ptr[i]
            out.append((
                int(ins.address),
                int(ins.size),
                ins.mnemonic.decode("ascii", "ignore"),
                ins.op_str.decode("ascii", "ignore"),
                bytes(ins.bytes[:ins.size]),
            ))
        if n > 0:
            self.lib.cs_free(ptr, n)
        return out

    def close(self):
        if self.handle.value:
            self.lib.cs_close(ctypes.byref(self.handle))


def load_rf_text(exe_path: str):
    with open(exe_path, "rb") as f:
        data = f.read()
    # Parse PE header to locate .text dynamically (RF.exe v1.20: VA=0x00401000, VSize=0x187252)
    e_lfanew = struct.unpack_from("<I", data, 0x3C)[0]
    num_sec = struct.unpack_from("<H", data, e_lfanew + 6)[0]
    opt_sz = struct.unpack_from("<H", data, e_lfanew + 20)[0]
    image_base = struct.unpack_from("<I", data, e_lfanew + 24 + 28)[0]
    sec_off = e_lfanew + 24 + opt_sz
    for i in range(num_sec):
        o = sec_off + i * 40
        name = data[o:o + 8].rstrip(b"\x00").decode("ascii", "ignore")
        vsize, vaddr, rsize, _ = struct.unpack_from("<IIII", data, o + 8)
        if name == ".text":
            return data, image_base + vaddr, min(vsize, rsize)
    return data, 0x00401000, 0x00187252


def main():
    if len(sys.argv) < 2:
        print("Usage: python rf_disasm.py <path/to/RF.exe> [disasm <hex_va> [count]]")
        sys.exit(1)

    exe = sys.argv[1]
    data, text_va, text_size = load_rf_text(exe)
    cs = CapstoneX86()

    if len(sys.argv) >= 4 and sys.argv[2] == "disasm":
        va = int(sys.argv[3], 16)
        n = int(sys.argv[4]) if len(sys.argv) >= 5 else 40
        off = va - 0x00400000
        for addr, sz, mnem, ops, raw in cs.disasm(data[off:off + n * 15], va, n):
            print(f"0x{addr:08X}:  {mnem:<8} {ops}")
        cs.close()
        return

    text = data[0x1000:0x1000 + text_size]
    call_targets = {}
    i = 0
    while i < len(text) - 5:
        if text[i] == 0xE8:
            rel = struct.unpack_from("<i", text, i + 1)[0]
            tgt = text_va + i + 5 + rel
            if text_va <= tgt < text_va + text_size:
                call_targets[tgt] = call_targets.get(tgt, 0) + 1
        i += 1

    print(f"RF.exe .text: 0x{text_va:08X}..0x{text_va+text_size:08X} ({text_size} bytes)")
    print(f"Direct CALL targets discovered: {len(call_targets)}")
    cs.close()


if __name__ == "__main__":
    main()
