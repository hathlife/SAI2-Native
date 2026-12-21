#!/usr/bin/env python3
"""Intra-function GPR/XMM/RFLAGS local register promotion & delayed writeback pass."""

try:
    from capstone.x86_const import X86_OP_IMM, X86_OP_MEM, X86_OP_REG
except ImportError:  # Allow importing module metadata without capstone installed
    X86_OP_REG = 1
    X86_OP_IMM = 2
    X86_OP_MEM = 3

# 32-bit register mask encoding: bits [0..15] = GPR 0..15, bits [16..31] = XMM 0..15
GPR_BIT = lambda i: 1 << i
XMM_BIT = lambda i: 1 << (16 + i)
RSP_BIT = GPR_BIT(4)

_READ_ONLY_MNEMS = frozenset(
    {
        "cmp",
        "test",
        "ucomisd",
        "ucomiss",
        "comisd",
        "comiss",
        "ptest",
        "push",
        "call",
        "jmp",
        "bt",
        "stmxcsr",
        "ldmxcsr",
        "loop",
        "loope",
        "loopne",
        "jrcxz",
    }
)

_PURE_DEF_MNEMS = frozenset(
    {
        "mov",
        "movabs",
        "movnti",
        "lea",
        "movzx",
        "movsx",
        "movsxd",
        "pop",
        "movaps",
        "movups",
        "movapd",
        "movupd",
        "movdqa",
        "movdqu",
        "movntdq",
        "movd",
        "movq",
        "movss",
        "movsd",
        "pmovzxbw",
        "pmovsxbw",
        "pmovzxwd",
        "pmovsxwd",
        "pmovzxdq",
        "pmovsxdq",
        "pmovzxbd",
        "pmovsxbd",
        "pshuflw",
        "pshufhw",
        "pshufd",
        "pextrb",
        "pextrw",
        "pextrd",
        "pextrq",
        "pmovmskb",
        "movmskps",
        "movmskpd",
        "cvtdq2pd",
        "cvtps2pd",
        "cvtdq2ps",
        "cvtpd2ps",
        "cvtsd2si",
        "cvtss2si",
        "cvttss2si",
        "cvttsd2si",
        "cvtps2dq",
        "cvttps2dq",
        "cvtpd2dq",
        "cvttpd2dq",
        "sqrtps",
        "rcpps",
        "rsqrtps",
    }
)

_SCALAR_PRESERVE_HI_MNEMS = frozenset(
    {
        "addss",
        "subss",
        "mulss",
        "divss",
        "addsd",
        "subsd",
        "mulsd",
        "divsd",
        "minss",
        "maxss",
        "minsd",
        "maxsd",
        "sqrtss",
        "sqrtsd",
        "cvtsi2ss",
        "cvtsi2sd",
        "cvtsd2ss",
        "cvtss2sd",
        "movlps",
        "movhps",
        "movlpd",
        "movlhps",
        "movhlps",
    }
)

_FLAG_EXPLICIT_MNEMS = frozenset(
    {
        "pushfq",
        "popfq",
        "stc",
        "clc",
        "cmc",
        "cld",
        "std",
        "lahf",
        "sahf",
        "adc",
        "sbb",
        "rcl",
        "rcr",
        "bt",
        "bts",
        "btr",
        "btc",
        "comisd",
        "ucomisd",
        "comiss",
        "ucomiss",
        "loope",
        "loopne",
    }
)

_STRING_BASE_MNEMS = frozenset(
    {
        "movsb",
        "movsw",
        "movsq",
        "stosb",
        "stosw",
        "stosd",
        "stosq",
        "scasb",
        "scasw",
        "scasd",
        "scasq",
        "cmpsb",
        "cmpsw",
        "cmpsq",
        "lodsb",
        "lodsw",
        "lodsd",
        "lodsq",
    }
)


def _normalize_mnem(raw_mnem: str) -> str:
    if raw_mnem == "repz ret":
        return "ret"
    if raw_mnem.startswith("lock "):
        return raw_mnem[5:]
    return raw_mnem


def _is_string_op(insn, mnem: str) -> bool:
    if mnem.startswith(("rep ", "repe ", "repne ")):
        return True
    if mnem in _STRING_BASE_MNEMS:
        return True
    if mnem in ("movsd", "cmpsd") and len(insn.operands) == 2:
        return insn.operands[0].type == X86_OP_MEM and insn.operands[1].type == X86_OP_MEM
    return False


def analyze_insn_reg_rw(insn, reg_map):
    """Extract (use_mask, full_def_mask, partial_def_mask) for one x86_64 instruction.

    - full_def_mask: 64-bit GPR / 32-bit GPR (implicit zero-extend) / full 128-bit XMM write.
    - partial_def_mask: 16/8-bit GPR or scalar SSE reg-reg op preserving upper bits (implicit read).
    """
    use_m = 0
    full_def = 0
    part_def = 0
    mnem = _normalize_mnem(insn.mnemonic)
    ops = insn.operands

    def reg_bit_and_kind(reg_id):
        name = insn.reg_name(reg_id)
        if not name:
            return 0, True
        if name in reg_map:
            idx, width = reg_map[name]
            return GPR_BIT(idx), width in ("64", "32")
        if name.startswith("xmm"):
            return XMM_BIT(int(name[3:])), True
        return 0, True

    # String operations (including string movsd/cmpsd where both operands are MEM)
    if _is_string_op(insn, mnem):
        has_rep = mnem.startswith(("rep ", "repe ", "repne "))
        base = mnem.split()[-1]
        if has_rep:
            use_m |= GPR_BIT(1)
            full_def |= GPR_BIT(1)
        if base.startswith("movs"):
            use_m |= GPR_BIT(6) | GPR_BIT(7)
            full_def |= GPR_BIT(6) | GPR_BIT(7)
        elif base.startswith("stos"):
            use_m |= GPR_BIT(0) | GPR_BIT(7)
            full_def |= GPR_BIT(7)
        elif base.startswith("scas"):
            use_m |= GPR_BIT(0) | GPR_BIT(7)
            full_def |= GPR_BIT(7)
        elif base.startswith("cmps"):
            use_m |= GPR_BIT(6) | GPR_BIT(7)
            full_def |= GPR_BIT(6) | GPR_BIT(7)
        elif base.startswith("lods"):
            use_m |= GPR_BIT(6) | GPR_BIT(0)
            full_def |= GPR_BIT(6)
            part_def |= GPR_BIT(0)
        return use_m, full_def, part_def

    # Self-zeroing idioms: xor eax, eax / pxor xmm0, xmm0 do not read previous register value.
    is_self_zero = (
        mnem in ("xor", "sub", "pxor", "xorps", "xorpd")
        and len(ops) == 2
        and ops[0].type == X86_OP_REG
        and ops[1].type == X86_OP_REG
        and ops[0].reg == ops[1].reg
    )
    if is_self_zero:
        bit, is_full = reg_bit_and_kind(ops[0].reg)
        if is_full:
            return 0, bit, 0
        return bit, 0, bit

    scalar_preserve_hi = (
        mnem in _SCALAR_PRESERVE_HI_MNEMS
        or (mnem == "cmpsd" and len(ops) == 3)
        or (
            mnem in ("movss", "movsd")
            and len(ops) == 2
            and ops[0].type == X86_OP_REG
            and ops[1].type == X86_OP_REG
        )
    )

    is_one_op_muldiv = mnem in ("mul", "imul", "div", "idiv") and len(ops) == 1
    is_three_op_imul = mnem == "imul" and len(ops) == 3

    for idx, op in enumerate(ops):
        if op.type == X86_OP_MEM:
            if op.mem.base:
                b, _ = reg_bit_and_kind(op.mem.base)
                use_m |= b
            if op.mem.index:
                b, _ = reg_bit_and_kind(op.mem.index)
                use_m |= b
        elif op.type == X86_OP_REG:
            b, is_full = reg_bit_and_kind(op.reg)
            if not b:
                continue
            if mnem in ("xchg", "xadd"):
                use_m |= b
                part_def |= b
                continue
            is_dst = (idx == 0) and (mnem not in _READ_ONLY_MNEMS) and (not is_one_op_muldiv)
            is_rmw = is_dst and (mnem not in _PURE_DEF_MNEMS) and (not is_three_op_imul)
            if is_dst:
                if is_rmw or not is_full or scalar_preserve_hi:
                    use_m |= b
                    part_def |= b
                else:
                    full_def |= b
            else:
                use_m |= b

    # Implicit register effects (stack ops, sign-extend, single-op mul/div, variable shifts, etc.)
    if mnem in ("push", "pop", "pushfq", "popfq", "call", "ret"):
        use_m |= RSP_BIT
        full_def |= RSP_BIT
    if mnem == "leave":
        use_m |= RSP_BIT | GPR_BIT(5)
        full_def |= RSP_BIT | GPR_BIT(5)
    if mnem == "cpuid":
        use_m |= GPR_BIT(0) | GPR_BIT(1)
        full_def |= GPR_BIT(0) | GPR_BIT(1) | GPR_BIT(2) | GPR_BIT(3)
    if mnem == "xlatb":
        use_m |= GPR_BIT(0) | GPR_BIT(3)
        part_def |= GPR_BIT(0)
    if mnem == "lahf":
        use_m |= GPR_BIT(0)
        part_def |= GPR_BIT(0)
    if mnem == "sahf":
        use_m |= GPR_BIT(0)
    if mnem in ("loop", "loope", "loopne"):
        use_m |= GPR_BIT(1)
        full_def |= GPR_BIT(1)
    if mnem == "jrcxz":
        use_m |= GPR_BIT(1)
    if mnem in ("cdq", "cqo", "cdqe", "cwde"):
        use_m |= GPR_BIT(0)
        full_def |= GPR_BIT(0) | (GPR_BIT(2) if mnem in ("cdq", "cqo") else 0)
    if is_one_op_muldiv:
        w = ops[0].size if ops else 8
        use_m |= GPR_BIT(0) | (GPR_BIT(2) if mnem in ("div", "idiv") and w > 1 else 0)
        if w <= 2:
            part_def |= GPR_BIT(0) | (GPR_BIT(2) if w == 2 else 0)
            use_m |= part_def
        else:
            full_def |= GPR_BIT(0) | GPR_BIT(2)
    if mnem in ("shl", "sal", "shr", "sar", "rol", "ror", "rcl", "rcr") and len(ops) == 2:
        if ops[1].type == X86_OP_REG:
            use_m |= GPR_BIT(1)  # CL
    return use_m, full_def, part_def


class RegPromoteAnalysis:
    """Computes local promotion sets and minimal sync/reload bitmasks for a FunctionCFG."""

    def __init__(self, cfg, image_base: int, reg_map: dict, try_ranges: list, trace_mode: str, has_ehandler: bool = False):
        self.cfg = cfg
        self.image_base = image_base
        self.reg_map = reg_map
        self.try_ranges = try_ranges  # [(begin_rva, end_rva), ...] from .xdata SCOPE_TABLE
        self.trace_mode = trace_mode
        self.has_ehandler = has_ehandler
        self.touched_mask = 0
        self.touches_flags = False
        self.touches_gs = False
        self.is_leaf = True
        self.insn_rw = {}
        self.live_in = {}
        self.live_out = {}
        self.call_reload_map = {}
        self.sync_flush_map = {}
        self.entry_load_mask = 0
        self._scan_instructions()
        self._solve_backward_liveness()
        self._solve_forward_may_dirty()

    def _in_try_scope(self, rva: int) -> bool:
        return any(lo <= rva < hi for lo, hi in self.try_ranges)

    def _is_sync_point(self, insn, rva: int) -> tuple:
        """Return (is_call_sync, is_func_exit, is_probe_flush, is_cond_exit)."""
        mnem = _normalize_mnem(insn.mnemonic)
        if mnem == "call":
            return True, False, False, False
        if mnem == "ret":
            return False, True, False, False
        if mnem == "jmp":
            if rva in getattr(self.cfg, "switch_targets", {}):
                return False, False, False, True
            if not (insn.operands and insn.operands[0].type == X86_OP_IMM):
                return False, True, False, False
            tgt_rva = insn.operands[0].imm - self.image_base
            if tgt_rva not in self.cfg.blocks:
                return False, True, False, False
        if (mnem.startswith("j") and mnem != "jmp") or mnem in ("loop", "loope", "loopne"):
            if insn.operands and insn.operands[0].type == X86_OP_IMM:
                tgt_rva = insn.operands[0].imm - self.image_base
                if tgt_rva not in self.cfg.blocks:
                    return False, False, False, True
        # Memory-accessing instructions inside __try flush dirty locals before SEH fault probes.
        if self._in_try_scope(rva) and mnem != "lea":
            is_non_stack_mem = False
            if _is_string_op(insn, mnem):
                is_non_stack_mem = True
            else:
                for op in insn.operands:
                    if op.type == X86_OP_MEM:
                        base_name = insn.reg_name(op.mem.base) if op.mem.base else ""
                        if not (base_name == "rsp" and not op.mem.index and not op.mem.segment):
                            is_non_stack_mem = True
                            break
            if is_non_stack_mem:
                return False, False, True, False
        return False, False, False, False

    def _scan_instructions(self):
        for _bb_rva, bb in self.cfg.blocks.items():
            for insn in bb["insns"]:
                rva = insn.address - self.image_base
                mnem = _normalize_mnem(insn.mnemonic)
                u, fd, pd = analyze_insn_reg_rw(insn, self.reg_map)
                is_call, is_exit, is_probe, is_cond_exit = self._is_sync_point(insn, rva)
                if is_call or is_cond_exit or (is_exit and mnem != "ret"):
                    self.is_leaf = False
                self.touched_mask |= (u | fd | pd)
                if (
                    self.cfg.insn_live_out.get(rva, 0) != 0
                    or mnem in _FLAG_EXPLICIT_MNEMS
                    or _is_string_op(insn, mnem)
                    or (mnem.startswith(("j", "cmov", "set")) and mnem not in ("jmp", "jrcxz"))
                ):
                    self.touches_flags = True
                for op in insn.operands:
                    if op.type == X86_OP_MEM and op.mem.segment and insn.reg_name(op.mem.segment) == "gs":
                        self.touches_gs = True
                self.insn_rw[rva] = (u, fd, pd, is_call, is_exit, is_probe, is_cond_exit)

        self.entry_load_mask = self.touched_mask
        if self.cfg.blocks and not self.has_ehandler:
            first_bb = next(iter(self.cfg.blocks.values()))
            seen_use_or_sync = 0
            killed_before_use = 0
            for insn in first_bb["insns"]:
                rva = insn.address - self.image_base
                u, fd, pd, is_call, is_exit, is_probe, is_cond_exit = self.insn_rw[rva]
                if is_call or is_exit or is_probe or is_cond_exit:
                    break
                seen_use_or_sync |= (u | pd)
                killed_before_use |= (fd & ~seen_use_or_sync)
            self.entry_load_mask &= ~killed_before_use

    def _solve_backward_liveness(self):
        for bb_rva in self.cfg.blocks:
            self.live_in[bb_rva] = 0
            self.live_out[bb_rva] = 0
        changed = True
        while changed:
            changed = False
            for bb_rva in reversed(list(self.cfg.blocks.keys())):
                bb = self.cfg.blocks[bb_rva]
                live = 0
                for s in bb["succs"]:
                    live |= self.live_in[s]
                self.live_out[bb_rva] = live
                for insn in reversed(bb["insns"]):
                    rva = insn.address - self.image_base
                    u, fd, pd, is_call, is_exit, _, is_cond_exit = self.insn_rw[rva]
                    if is_call:
                        self.call_reload_map[rva] = live & self.touched_mask
                        live = self.touched_mask
                    elif is_exit:
                        live = self.touched_mask
                    elif is_cond_exit:
                        live = self.touched_mask
                    else:
                        live = (u | pd) | (live & ~fd)
                if live != self.live_in[bb_rva]:
                    self.live_in[bb_rva] = live
                    changed = True

    def _solve_forward_may_dirty(self):
        bb_order = list(self.cfg.blocks.keys())
        preds = {b: [] for b in bb_order}
        for b, bb in self.cfg.blocks.items():
            for s in bb["succs"]:
                preds[s].append(b)
        dirty_in = {b: 0 for b in bb_order}
        dirty_out = {b: 0 for b in bb_order}
        changed = True
        while changed:
            changed = False
            for b in bb_order:
                d = 0
                for p in preds[b]:
                    d |= dirty_out[p]
                dirty_in[b] = d
                for insn in self.cfg.blocks[b]["insns"]:
                    rva = insn.address - self.image_base
                    _, fd, pd, is_call, is_exit, is_probe, is_cond_exit = self.insn_rw[rva]
                    if is_probe or is_cond_exit:
                        self.sync_flush_map[rva] = d | fd | pd
                    if is_call:
                        d |= RSP_BIT
                        self.sync_flush_map[rva] = d
                        d = 0
                    elif is_exit:
                        if _normalize_mnem(insn.mnemonic) == "ret":
                            d |= RSP_BIT
                        self.sync_flush_map[rva] = d
                        d = 0
                    else:
                        d |= (fd | pd)
                if d != dirty_out[b]:
                    dirty_out[b] = d
                    changed = True


def emit_prologue_loads(ana: RegPromoteAnalysis, indent: str = "    ") -> list:
    lines = []
    for i in range(16):
        if ana.touched_mask & GPR_BIT(i):
            init = f"ctx->gpr[{i}]" if (ana.entry_load_mask & GPR_BIT(i)) else "0ULL"
            lines.append(f"{indent}uint64_t r{i} = {init};")
    for i in range(16):
        if ana.touched_mask & XMM_BIT(i):
            init = f"recomp::rd_xmm(ctx, {i})" if (ana.entry_load_mask & XMM_BIT(i)) else "vdupq_n_u8(0)"
            lines.append(f"{indent}uint8x16_t x{i} = {init};")
    if ana.touches_flags:
        lines.append(f"{indent}uint64_t rf = ctx->rflags;")
    if ana.touches_gs:
        lines.append(f"{indent}const uint64_t gs_base = ctx->gs_base;")
    return lines


def emit_flush_mask(mask: int, include_flags: bool, indent: str = "    ") -> list:
    lines = []
    for i in range(16):
        if mask & GPR_BIT(i):
            lines.append(f"{indent}ctx->gpr[{i}] = r{i};")
    for i in range(16):
        if mask & XMM_BIT(i):
            lines.append(f"{indent}recomp::wr_xmm(ctx, {i}, x{i});")
    if include_flags:
        lines.append(f"{indent}ctx->rflags = rf;")
    return lines


def emit_reload_mask(mask: int, include_flags: bool, indent: str = "    ") -> list:
    lines = []
    for i in range(16):
        if mask & GPR_BIT(i):
            lines.append(f"{indent}r{i} = ctx->gpr[{i}];")
    for i in range(16):
        if mask & XMM_BIT(i):
            lines.append(f"{indent}x{i} = recomp::rd_xmm(ctx, {i});")
    if include_flags:
        lines.append(f"{indent}rf = ctx->rflags;")
    return lines
