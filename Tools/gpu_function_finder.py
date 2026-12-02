#!/usr/bin/env python3
"""GPU function finder: lists the game functions that talk to the Xbox 360 GPU.

First step of the Metal renderer plan (Documentation/METAL_RENDERER_PLAN.md). It finds the
game's copy of the Xbox 360 Direct3D library, whose functions a later step replaces with
Metal code.

It reads the C++ that ReXGlue's translator wrote (`rexglue codegen`). Before the code of each
guest instruction the translator writes the instruction as a comment, such as
`// lis r11,-16382`, so this script sees every instruction without its own decoder.

It looks for:
  a) PM4 type-3 packet headers built in registers (lis/li/ori/oris/rlwinm/rlwimi/...), such as
     0xC0022200 = DRAW_INDX with 3 data words. Bits 31-30 must be 11, bits 14-8 a known PM4
     opcode, bit 15 and bits 7-1 zero. The count bits may be unknown (built at run time).
  b) calls to the kernel's video functions (__imp__Vd*), and GPU register accesses
     (REX_GPU_STORE32 / REX_GPU_LOAD32, the memory-mapped GPU registers);
  c) the callers of those functions, a few levels up (the Direct3D API layer).

PRIVATE USE ONLY. It must run where the translated game code already is: the private CI,
never this PC and never public CI. Its output holds only addresses, counts, PM4 opcode names,
kernel import names and call depths: no code, no disassembly, no game data.

usage: gpu_function_finder.py <generated dir> <out dir> [--depth N] [--top N]
       gpu_function_finder.py --self-test
"""
import argparse
import collections
import json
import os
import re
import sys

M32 = 0xFFFFFFFF

# PM4 type-3 opcodes (ReXGlue include/rex/xenos/packet.h).
PM4 = {
    0x48: "ME_INIT", 0x10: "NOP", 0x3F: "INDIRECT_BUFFER", 0x37: "INDIRECT_BUFFER_PFD",
    0x26: "WAIT_FOR_IDLE", 0x3C: "WAIT_REG_MEM", 0x52: "WAIT_REG_EQ", 0x53: "WAIT_REG_GTE",
    0x5C: "WAIT_UNTIL_READ", 0x5D: "WAIT_IB_PFD_COMPLETE", 0x21: "REG_RMW", 0x3E: "REG_TO_MEM",
    0x3D: "MEM_WRITE", 0x4F: "MEM_WRITE_CNTR", 0x44: "COND_EXEC", 0x45: "COND_WRITE",
    0x46: "EVENT_WRITE", 0x58: "EVENT_WRITE_SHD", 0x59: "EVENT_WRITE_CFL",
    0x5A: "EVENT_WRITE_EXT", 0x5B: "EVENT_WRITE_ZPD", 0x22: "DRAW_INDX", 0x36: "DRAW_INDX_2",
    0x34: "DRAW_INDX_BIN", 0x35: "DRAW_INDX_2_BIN", 0x23: "VIZ_QUERY", 0x25: "SET_STATE",
    0x2D: "SET_CONSTANT", 0x55: "SET_CONSTANT2", 0x56: "SET_SHADER_CONSTANTS",
    0x2F: "LOAD_ALU_CONSTANT", 0x27: "IM_LOAD", 0x2B: "IM_LOAD_IMMEDIATE",
    0x2E: "LOAD_CONSTANT_CONTEXT", 0x3B: "INVALIDATE_STATE", 0x4A: "SET_SHADER_BASES",
    0x4B: "SET_BIN_BASE_OFFSET", 0x50: "SET_BIN_MASK", 0x51: "SET_BIN_SELECT",
    0x5E: "CONTEXT_UPDATE", 0x54: "INTERRUPT", 0x64: "XE_SWAP", 0x2C: "IM_STORE",
    0x60: "SET_BIN_MASK_LO", 0x61: "SET_BIN_MASK_HI", 0x62: "SET_BIN_SELECT_LO",
    0x63: "SET_BIN_SELECT_HI",
}

FUNC_RE = re.compile(r"^DEFINE_REX_FUNC\(([A-Za-z_][A-Za-z0-9_]*)\)")
INSN_RE = re.compile(r"^\s*// ([a-z][a-z0-9.+-]*)(?: (.*))?$")
CALL_RE = re.compile(r"\b([A-Za-z_][A-Za-z0-9_]*)\(ctx, base\)")
GPU_STORE_RE = re.compile(r"\bREX_GPU_STORE32\b")
GPU_LOAD_RE = re.compile(r"\bREX_GPU_LOAD32\b")
REG_RE = re.compile(r"^r(\d+)$")

# Instructions whose first register operand is read, not written.
NO_WRITE_PREFIXES = ("st", "cmp", "b", "mt", "tw", "td", "dcb", "icb", "sync", "eieio",
                     "isync", "lwsync", "ptesync", "nop", "sc", "rfi", "tlb", "slb", "dss")
VOLATILE = [0] + list(range(3, 13))


def u32(v):
    return v & M32


def rotl(v, n):
    n &= 31
    return u32((v << n) | (v >> (32 - n))) if n else u32(v)


def mask(mb, me):
    """PowerPC MASK(mb, me), big-endian bit numbers."""
    m = 0
    i = mb
    while True:
        m |= 1 << (31 - i)
        if i == me:
            break
        i = (i + 1) & 31
    return m


UNKNOWN = (0, 0)  # (bits known to be 1, bits known to be 0)


def const(v):
    v = u32(v)
    return (v, u32(~v))


def known(s):
    return (s[0] | s[1]) == M32


def rot_state(s, n):
    return (rotl(s[0], n), rotl(s[1], n))


def header_of(s):
    """(opcode name, count or None) if the register holds a PM4 type-3 header, else None."""
    ones, zeros = s
    if (ones >> 30) != 3:
        return None
    # Bits 15-0 must be known: bit 15 zero, bits 14-8 the opcode, bits 7-1 zero, bit 0 free.
    if ((ones | zeros) & 0xFFFE) != 0xFFFE:
        return None
    if ones & 0x80FE:
        return None
    op = (ones >> 8) & 0x7F
    name = PM4.get(op)
    if not name:
        return None
    count = None
    if ((ones | zeros) & 0x3FFF0000) == 0x3FFF0000:
        count = ((ones >> 16) & 0x3FFF) + 1
    return name, count


def parse_int(t):
    t = t.strip()
    return int(t, 16) if t.lower().startswith(("0x", "-0x")) else int(t)


class Func:
    __slots__ = ("name", "module", "headers", "dyn_headers", "vd", "gpu_store", "gpu_load",
                 "calls", "insns")

    def __init__(self, name, module):
        self.name = name
        self.module = module
        self.headers = collections.Counter()      # opcode -> sites with a known count
        self.dyn_headers = collections.Counter()  # opcode -> sites with a run-time count
        self.vd = collections.Counter()           # kernel video import -> call sites
        self.gpu_store = 0
        self.gpu_load = 0
        self.calls = collections.Counter()        # callee name -> call sites
        self.insns = 0

    def is_seed(self):
        return bool(self.headers or self.dyn_headers or self.vd or self.gpu_store or self.gpu_load)

    def opcodes(self):
        return set(self.headers) | set(self.dyn_headers)


class Tracker:
    """Known bits of r0-r31 inside one function (straight-line, labels ignored)."""

    def __init__(self, func):
        self.f = func
        self.r = {}

    def get(self, reg):
        return self.r.get(reg, UNKNOWN)

    def set(self, reg, s):
        if s == UNKNOWN:
            self.r.pop(reg, None)
            return
        self.r[reg] = (u32(s[0]), u32(s[1]))
        h = header_of(self.r[reg])
        if h:
            name, count = h
            (self.f.headers if count else self.f.dyn_headers)[name] += 1

    def step(self, op, args):
        regs = [a.strip() for a in args.split(",")] if args else []
        base = op.rstrip(".")

        def r(i):
            m = REG_RE.match(regs[i]) if i < len(regs) else None
            return int(m.group(1)) if m else None

        try:
            if base == "li":
                self.set(r(0), const(parse_int(regs[1])))
            elif base == "lis":
                self.set(r(0), const(parse_int(regs[1]) << 16))
            elif base in ("addi", "subi", "addis"):
                d, a, imm = r(0), r(1), parse_int(regs[2])
                if base == "subi":
                    imm = -imm
                if base == "addis":
                    imm <<= 16
                src = self.get(a) if a is not None else const(0)
                if known(src):
                    self.set(d, const(src[0] + imm))
                elif imm == 0:
                    self.set(d, src)
                elif base == "addis":  # the low half is unchanged
                    self.set(d, (src[0] & 0xFFFF, src[1] & 0xFFFF))
                else:
                    self.set(d, UNKNOWN)
            elif base in ("ori", "oris"):
                imm = u32(parse_int(regs[2]) << (16 if base == "oris" else 0))
                s = self.get(r(1))
                self.set(r(0), (s[0] | imm, s[1] & ~imm))
            elif base in ("xori", "xoris"):
                imm = u32(parse_int(regs[2]) << (16 if base == "xoris" else 0))
                s = self.get(r(1))
                self.set(r(0), ((s[0] & ~imm) | (s[1] & imm), (s[1] & ~imm) | (s[0] & imm)))
            elif base in ("andi", "andis"):
                imm = u32(parse_int(regs[2]) << (16 if base == "andis" else 0))
                s = self.get(r(1))
                self.set(r(0), (s[0] & imm, s[1] | u32(~imm)))
            elif base == "mr":
                self.set(r(0), self.get(r(1)))
            elif base == "or":
                s, t = self.get(r(1)), self.get(r(2))
                self.set(r(0), (s[0] | t[0], s[1] & t[1]))
            elif base in ("rlwinm", "rotlwi", "clrlwi"):
                s = self.get(r(1))
                if base == "rlwinm":
                    sh, m = parse_int(regs[2]), mask(parse_int(regs[3]), parse_int(regs[4]))
                elif base == "rotlwi":
                    sh, m = parse_int(regs[2]), M32
                else:
                    sh, m = 0, mask(parse_int(regs[2]), 31)
                rs = rot_state(s, sh)
                self.set(r(0), (rs[0] & m, rs[1] | u32(~m)))
            elif base == "rlwimi":
                s, a = self.get(r(1)), self.get(r(0))
                sh, m = parse_int(regs[2]), mask(parse_int(regs[3]), parse_int(regs[4]))
                rs = rot_state(s, sh)
                nm = u32(~m)
                self.set(r(0), ((rs[0] & m) | (a[0] & nm), (rs[1] & m) | (a[1] & nm)))
            elif base in ("bl", "bctrl", "blrl") or (base.startswith("b") and base.endswith("l")
                                                       and base not in ("bl",)):
                for v in VOLATILE:
                    self.r.pop(v, None)
            elif op.startswith(NO_WRITE_PREFIXES):
                # Stores with update write their base register.
                if op.startswith("st") and op.rstrip(".").endswith(("u", "ux")):
                    m = re.search(r"\(r(\d+)\)", args or "")
                    if m:
                        self.r.pop(int(m.group(1)), None)
                    elif len(regs) > 1 and r(1) is not None:
                        self.r.pop(r(1), None)
            else:
                d = r(0)
                if d is not None:
                    self.r.pop(d, None)
                # Loads with update also write their base register.
                if op.startswith("l") and op.rstrip(".").endswith(("u", "ux")):
                    m = re.search(r"\(r(\d+)\)", args or "")
                    if m:
                        self.r.pop(int(m.group(1)), None)
                    elif len(regs) > 1 and r(1) is not None:
                        self.r.pop(r(1), None)
        except (ValueError, IndexError, TypeError):
            d = r(0) if regs else None
            if d is not None:
                self.r.pop(d, None)


def scan_file(path, module, funcs):
    cur = None
    tr = None
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            if line.startswith("DEFINE_REX_FUNC("):
                m = FUNC_RE.match(line)
                if m:
                    cur = Func(m.group(1), module)
                    funcs[(module, cur.name)] = cur
                    tr = Tracker(cur)
                continue
            if cur is None:
                continue
            if line.startswith("}"):
                cur = None
                continue
            s = line.lstrip()
            if s.startswith("// "):
                m = INSN_RE.match(line.rstrip("\n"))
                if m:
                    cur.insns += 1
                    tr.step(m.group(1), m.group(2))
                continue
            if "(ctx, base)" in line:
                for callee in CALL_RE.findall(line):
                    if callee.startswith("REX_"):
                        continue
                    cur.calls[callee] += 1
                    if callee.startswith("__imp__Vd"):
                        cur.vd[callee[len("__imp__"):]] += 1
            if "REX_GPU_" in line:
                cur.gpu_store += len(GPU_STORE_RE.findall(line))
                cur.gpu_load += len(GPU_LOAD_RE.findall(line))


def address(name):
    m = re.match(r"^sub_([0-9A-F]{8})$", name)
    return int(m.group(1), 16) if m else None


def analyze(gen_dir, max_depth):
    funcs = {}
    modules = sorted(d for d in os.listdir(gen_dir) if os.path.isdir(os.path.join(gen_dir, d)))
    files = 0
    for mod in modules:
        for fn in sorted(os.listdir(os.path.join(gen_dir, mod))):
            if fn.endswith(".cpp"):
                scan_file(os.path.join(gen_dir, mod, fn), mod, funcs)
                files += 1

    # Names are unique per module; a call goes to a function of the same module.
    callers = collections.defaultdict(collections.Counter)  # callee key -> caller key -> sites
    fan_in = collections.Counter()
    for key, f in funcs.items():
        for callee, n in f.calls.items():
            ck = (f.module, callee)
            if ck in funcs:
                callers[ck][key] += n
                fan_in[ck] += n

    seeds = {k for k, f in funcs.items() if f.is_seed()}
    depth = {k: 0 for k in seeds}
    frontier = list(seeds)
    for d in range(1, max_depth + 1):
        nxt = []
        for k in frontier:
            for c in callers.get(k, ()):
                if c not in depth:
                    depth[c] = d
                    nxt.append(c)
        frontier = nxt

    # Opcodes and imports each function leads to, through callees inside the found set.
    reach_ops = {k: set(funcs[k].opcodes()) for k in depth}
    reach_vd = {k: set(funcs[k].vd) for k in depth}
    reach_gpu = {k: bool(funcs[k].gpu_store or funcs[k].gpu_load) for k in depth}
    changed = True
    while changed:
        changed = False
        for k in depth:
            f = funcs[k]
            for callee in f.calls:
                ck = (f.module, callee)
                if ck in depth and ck != k:
                    if not reach_ops[ck] <= reach_ops[k]:
                        reach_ops[k] |= reach_ops[ck]
                        changed = True
                    if not reach_vd[ck] <= reach_vd[k]:
                        reach_vd[k] |= reach_vd[ck]
                        changed = True
                    if reach_gpu[ck] and not reach_gpu[k]:
                        reach_gpu[k] = True
                        changed = True

    rows = []
    for k, d in depth.items():
        f = funcs[k]
        addr = address(f.name)
        rows.append({
            "module": f.module,
            "function": f.name,
            "address": f"0x{addr:08X}" if addr is not None else None,
            "depth": d,
            "call_sites_to_it": fan_in[k],
            "callers": len(callers.get(k, ())),
            "header_sites": sum(f.headers.values()) + sum(f.dyn_headers.values()),
            "opcodes": sorted(f.opcodes()),
            "opcodes_reached": sorted(reach_ops[k]),
            "vd_imports": dict(sorted(f.vd.items())),
            "vd_reached": sorted(reach_vd[k]),
            "gpu_register_stores": f.gpu_store,
            "gpu_register_loads": f.gpu_load,
            "gpu_register_reached": reach_gpu[k],
            "size_insns": f.insns,
        })

    opcode_sites = collections.Counter()
    opcode_funcs = collections.Counter()
    vd_sites = collections.Counter()
    for k in seeds:
        f = funcs[k]
        for op in f.opcodes():
            opcode_funcs[op] += 1
            opcode_sites[op] += f.headers[op] + f.dyn_headers[op]
        for name, n in f.vd.items():
            vd_sites[name] += n

    blocks = collections.Counter()
    for k in seeds:
        a = address(funcs[k].name)
        if a is not None:
            blocks[(funcs[k].module, a & 0xFFFF0000)] += 1

    totals = {
        "files": files,
        "modules": modules,
        "functions": len(funcs),
        "functions_per_module": dict(collections.Counter(f.module for f in funcs.values())),
        "seeds": len(seeds),
        "seeds_with_pm4_headers": sum(1 for k in seeds if funcs[k].opcodes()),
        "seeds_with_vd_imports": sum(1 for k in seeds if funcs[k].vd),
        "seeds_with_gpu_registers": sum(1 for k in seeds if funcs[k].gpu_store or funcs[k].gpu_load),
        "found_per_depth": dict(sorted(collections.Counter(depth.values()).items())),
        "max_depth": max_depth,
    }
    return {
        "totals": totals,
        "opcode_sites": dict(opcode_sites.most_common()),
        "opcode_functions": dict(opcode_funcs.most_common()),
        "vd_import_sites": dict(vd_sites.most_common()),
        "seed_blocks": [{"module": m, "block": f"0x{b:08X}", "functions": n}
                        for (m, b), n in sorted(blocks.items())],
        "functions": sorted(rows, key=lambda x: (x["depth"], -x["call_sites_to_it"], x["function"])),
    }


def fmt_list(xs, limit=6):
    xs = list(xs)
    return ", ".join(xs[:limit]) + (f" +{len(xs) - limit}" if len(xs) > limit else "") if xs else "-"


def summary_md(res, top):
    t = res["totals"]
    out = ["## GPU function finder (Metal renderer, step 1)", "",
           "Only addresses, counts, PM4 opcode names, kernel import names and call depths.", "",
           f"- Files read: {t['files']} in {', '.join(t['modules'])}; functions: {t['functions']} "
           f"({', '.join(f'{m} {n}' for m, n in t['functions_per_module'].items())})",
           f"- Functions that touch the GPU directly (depth 0): **{t['seeds']}** "
           f"(PM4 headers {t['seeds_with_pm4_headers']}, video imports {t['seeds_with_vd_imports']}, "
           f"GPU registers {t['seeds_with_gpu_registers']})",
           f"- Found per call depth (0 = touches the GPU, 1 = calls one, ...): "
           + ", ".join(f"{d}: {n}" for d, n in t["found_per_depth"].items()), "",
           "### PM4 packet headers built in code", "",
           "| Opcode | Sites | Functions |", "|---|---:|---:|"]
    for op, n in res["opcode_sites"].items():
        out.append(f"| {op} | {n} | {res['opcode_functions'][op]} |")
    out += ["", "### Kernel video imports (call sites)", "", "| Import | Sites |", "|---|---:|"]
    for name, n in res["vd_import_sites"].items():
        out.append(f"| {name} | {n} |")
    out += ["", "### Address blocks (64 KB) holding depth-0 functions", "",
            "| Module | Block | Functions |", "|---|---|---:|"]
    for b in res["seed_blocks"]:
        out.append(f"| {b['module']} | {b['block']} | {b['functions']} |")

    def table(title, rows):
        lines = ["", f"### {title}", "",
                 "| Function | Module | Depth | Call sites to it | Callers | Opcodes (own) | Leads to | Video imports | GPU regs st/ld | Insns |",
                 "|---|---|---:|---:|---:|---|---|---|---|---:|"]
        for r in rows:
            lines.append(
                f"| {r['address'] or r['function']} | {r['module']} | {r['depth']} | {r['call_sites_to_it']} | "
                f"{r['callers']} | {fmt_list(r['opcodes'])} | {fmt_list(r['opcodes_reached'])} | "
                f"{fmt_list(r['vd_reached'], 4)} | {r['gpu_register_stores']}/{r['gpu_register_loads']} | "
                f"{r['size_insns']} |")
        return lines

    fns = res["functions"]
    out += table(f"Top {top} depth-0 functions by call sites to them",
                 sorted([r for r in fns if r["depth"] == 0], key=lambda r: -r["call_sites_to_it"])[:top])
    out += table(f"Top {top} depth-0 functions by PM4 header sites",
                 sorted([r for r in fns if r["depth"] == 0], key=lambda r: -r["header_sites"])[:top])
    draw = [r for r in fns if r["depth"] <= 2 and
            any(o.startswith("DRAW_INDX") for o in r["opcodes_reached"])]
    out += table(f"Top {top} functions that lead to a draw packet (depth 0-2), by call sites",
                 sorted(draw, key=lambda r: -r["call_sites_to_it"])[:top])
    out += table(f"Top {top} candidates for the Direct3D API layer (depth 1-{t['max_depth']}), by call sites",
                 sorted([r for r in fns if r["depth"] >= 1], key=lambda r: -r["call_sites_to_it"])[:top])
    vd = [r for r in fns if r["vd_imports"]]
    out += table("Every function that calls a kernel video import",
                 sorted(vd, key=lambda r: r["function"]))
    return "\n".join(out) + "\n"


def write_tsv(res, path):
    cols = ["module", "function", "address", "depth", "call_sites_to_it", "callers",
            "header_sites", "opcodes", "opcodes_reached", "vd_imports", "vd_reached",
            "gpu_register_stores", "gpu_register_loads", "gpu_register_reached", "size_insns"]
    with open(path, "w", encoding="utf-8") as f:
        f.write("\t".join(cols) + "\n")
        for r in res["functions"]:
            vals = []
            for c in cols:
                v = r[c]
                if isinstance(v, list):
                    v = " ".join(v)
                elif isinstance(v, dict):
                    v = " ".join(f"{k}:{n}" for k, n in v.items())
                vals.append("" if v is None else str(v))
            f.write("\t".join(vals) + "\n")


SELF_TEST = """\
DEFINE_REX_FUNC(sub_82000000) {
\tREX_FUNC_PROLOGUE();
\t// lis r11,-16382
\tctx.r11.s64 = -1073872896;
\t// ori r11,r11,8704
\tctx.r11.u64 = ctx.r11.u64 | 8704;
\t// stw r11,0(r31)
\tREX_STORE_U32(ctx.r31.u32 + 0, ctx.r11.u32);
\t// rlwinm r10,r4,16,2,15
\t// oris r10,r10,49152
\t// ori r10,r10,13824
\t// li r9,15360
\t// oris r9,r9,49157
\t// bl 0x82000100
\tctx.lr = 0x82000034;
\t__imp__VdSwap(ctx, base);
\t// li r9,8704
\t// stw r9,4(r31)
\t// lis r8,-16384
\t// ori r8,r8,8704
\t// ori r7,r6,8704
\tREX_GPU_STORE32(0x7FC80714, ctx.r3.u32);
\treturn;
}

DEFINE_REX_FUNC(sub_82000100) {
\t// mr r31,r3
\tsub_82000000(ctx, base);
\tsub_82000000(ctx, base);
\tREX_MUSTTAIL return sub_82000000(ctx, base);
}

DEFINE_REX_FUNC(sub_82000200) {
\tsub_82000100(ctx, base);
}

DEFINE_REX_FUNC(sub_82000300) {
\t// lis r3,-16384
\t// ori r3,r3,1
\tsub_82000200(ctx, base);
}
"""


def self_test():
    import tempfile
    with tempfile.TemporaryDirectory() as d:
        os.makedirs(os.path.join(d, "mod"))
        with open(os.path.join(d, "mod", "x_recomp.0.cpp"), "w") as f:
            f.write(SELF_TEST)
        res = analyze(d, 3)
    by = {r["function"]: r for r in res["functions"]}
    a = by["sub_82000000"]
    checks = [
        ("DRAW_INDX with known count", res["opcode_sites"].get("DRAW_INDX"), 2),  # 0xC0022200, 0xC0002200
        ("DRAW_INDX_2 with run-time count", res["opcode_sites"].get("DRAW_INDX_2"), 1),
        ("WAIT_REG_MEM", res["opcode_sites"].get("WAIT_REG_MEM"), 1),
        ("li 8704 alone is not a header", sum(res["opcode_sites"].values()), 4),
        ("VdSwap", a["vd_imports"], {"VdSwap": 1}),
        ("GPU register store", a["gpu_register_stores"], 1),
        ("depth-0 call sites", a["call_sites_to_it"], 3),
        ("depth 1", by["sub_82000100"]["depth"], 1),
        ("depth 2", by["sub_82000200"]["depth"], 2),
        ("depth 3", by["sub_82000300"]["depth"], 3),
        ("depth 3 leads to draws", "DRAW_INDX" in by["sub_82000300"]["opcodes_reached"], True),
        ("0xC0000001 is not a header", by["sub_82000300"]["opcodes"], []),
    ]
    bad = 0
    for name, got, want in checks:
        ok = got == want
        bad += not ok
        print(f"{'ok  ' if ok else 'FAIL'} {name}: {got!r}" + ("" if ok else f" (want {want!r})"))
    print(summary_md(res, 5)[:600])
    return 1 if bad else 0


def main():
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("generated", nargs="?")
    p.add_argument("out", nargs="?")
    p.add_argument("--depth", type=int, default=4)
    p.add_argument("--top", type=int, default=40)
    p.add_argument("--self-test", action="store_true")
    a = p.parse_args()
    if a.self_test:
        return self_test()
    if not a.generated or not a.out:
        p.error("need <generated dir> and <out dir>")
    os.makedirs(a.out, exist_ok=True)
    res = analyze(a.generated, a.depth)
    with open(os.path.join(a.out, "gpu_functions.json"), "w", encoding="utf-8") as f:
        json.dump(res, f, indent=1)
    write_tsv(res, os.path.join(a.out, "gpu_functions.tsv"))
    md = summary_md(res, a.top)
    with open(os.path.join(a.out, "gpu_scan_summary.md"), "w", encoding="utf-8") as f:
        f.write(md)
    t = res["totals"]
    print(f"functions {t['functions']}, depth-0 {t['seeds']}, per depth {t['found_per_depth']}")
    print("opcode sites:", res["opcode_sites"])
    print("video imports:", res["vd_import_sites"])
    return 0


if __name__ == "__main__":
    sys.exit(main())
