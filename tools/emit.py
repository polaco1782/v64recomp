"""A small two-pass C emitter. Unsupported instructions are reported explicitly."""
from __future__ import annotations

from collections import Counter
from dataclasses import dataclass
import struct
import sys

import rabbitizer

from common import RecompError

# Set to True to log translation progress, issues, and native OS/HW hooks.
# Messages go to stderr; False keeps the emitter silent.
LOG_EMISSION = True
# Per-function/instruction traces (calls, checkpoints, memory) are noisy; opt in here.
LOG_EMISSION_VERBOSE = False


def log_emission(message: str, *args: object, verbose: bool = False) -> None:
    if LOG_EMISSION and (not verbose or LOG_EMISSION_VERBOSE):
        print('[emit] ' + (message % args if args else message), file=sys.stderr, flush=True)


# Canonical opcodes keep pseudoinstructions out of the lowering rules.
rabbitizer.config.pseudos_enablePseudos = False

SUPPORTED = set("""
nop cache tlbp tlbr tlbwi lui addiu addi addu add subu sub daddiu dadd daddu dsubu
and or xor nor andi ori xori slt sltu slti sltiu
sll srl sra sllv srlv srav dsll dsrl dsra dsll32 dsrl32 dsra32 dsllv dsrlv dsrav
mult multu div divu mfhi mflo mthi mtlo
dmult dmultu ddiv ddivu break syscall teq
lb lbu lh lhu lw lwu ld sb sh sw sd
lwl lwr ldl ldr swl swr sdl sdr
mtc1 mfc1 dmtc1 dmfc1 lwc1 swc1 ldc1 sdc1
beq bne blez bgtz bltz bgez beql bnel blezl bgtzl bltzl bgezl b
j jal jalr jr
bltzal bgezal bltzall bgezall
""".split())

LINK_BRANCHES = {'bltzal': 'bltz', 'bgezal': 'bgez', 'bltzall': 'bltz', 'bgezall': 'bgez'}

FP_BINARY = {'add', 'sub', 'mul', 'div'}
FP_UNARY = {'sqrt', 'abs', 'neg', 'mov'}
FP_CONDITIONS = ('f', 'un', 'eq', 'ueq', 'olt', 'ult', 'ole', 'ule',
                 'sf', 'ngle', 'seq', 'ngl', 'lt', 'nge', 'le', 'ngt')
SUPPORTED.update(f'{op}.{fmt}' for op in FP_BINARY | FP_UNARY for fmt in ('s', 'd'))
SUPPORTED.update(f'c.{cond}.{fmt}' for cond in FP_CONDITIONS for fmt in ('s', 'd'))
# Rabbitizer spells the double signaling-false predicate "c.df.d".
SUPPORTED.add('c.df.d')
SUPPORTED.update(('cfc1', 'ctc1', 'bc1f', 'bc1t', 'bc1fl', 'bc1tl',
                  'cvt.s.d', 'cvt.s.w', 'cvt.s.l', 'cvt.d.s', 'cvt.d.w', 'cvt.d.l',
                  'cvt.w.s', 'cvt.w.d', 'cvt.l.s', 'cvt.l.d'))
SUPPORTED.update(f'{op}.{integer}.{fmt}' for op in ('round', 'trunc', 'ceil', 'floor')
                 for integer in ('w', 'l') for fmt in ('s', 'd'))

LOAD_OPS = {'lb', 'lbu', 'lh', 'lhu', 'lw', 'lwu', 'ld'}
LOAD_HELPERS = {1: 'recomp_load8', 2: 'recomp_load16', 4: 'recomp_load32', 8: 'recomp_load64'}
STORE_HELPERS = {1: 'recomp_store8', 2: 'recomp_store16', 4: 'recomp_store32', 8: 'recomp_store64'}
RAM_LOAD_HELPERS = {width: f'recomp_ram_load{width * 8}' for width in LOAD_HELPERS}
RAM_STORE_HELPERS = {width: f'recomp_ram_store{width * 8}' for width in STORE_HELPERS}
MEMORY_WIDTHS = {'lb': 1, 'lbu': 1, 'sb': 1, 'lh': 2, 'lhu': 2, 'sh': 2,
                 'lw': 4, 'lwu': 4, 'sw': 4, 'lwc1': 4, 'swc1': 4,
                 'ld': 8, 'sd': 8, 'ldc1': 8, 'sdc1': 8}

def fp_error(i: 'Instruction', fpu_fr: int = 0) -> str | None:
    op = i.opcode
    if op in ('cfc1', 'ctc1') and i.rd != 31:
        return 'only FCR31 control access is supported'
    if op.startswith('bc1') and i.rt > 3:
        return 'only floating-point condition code zero is supported'
    parts = op.split('.')
    if len(parts) < 2 or parts[-1] not in ('s', 'd', 'w', 'l'):
        return None
    if parts[0] == 'c' and i.shift:
        return 'only floating-point condition code zero is supported'
    double_regs = []
    if parts[-1] in ('d', 'l'):
        double_regs.append(i.rd)  # fs
        if parts[0] in FP_BINARY or parts[0] == 'c': double_regs.append(i.rt)  # ft
    if ((len(parts) == 2 and parts[-1] in ('d', 'l')) or (len(parts) == 3 and parts[1] in ('d', 'l'))):
        double_regs.append(i.shift)  # fd
    if fpu_fr == 0 and any(reg % 2 for reg in double_regs):
        return 'FR=0 double register must be even'
    return None


CP0_CLOCK_REGISTERS = {9: 'count', 11: 'compare'}

# CP0 word transfers that the native TLB models, keyed by the instruction's rd.
CP0_TLB_REGISTERS = {
    0: ('tlb_index', 0x8000003f),
    2: ('tlb_entry_lo[0]', 0x03ffffff),
    3: ('tlb_entry_lo[1]', 0x03ffffff),
    4: ('tlb_context', 'recomp_set_tlb_context'),
    5: ('tlb_page_mask', 0x01ffe000),
    6: ('tlb_wired', 'recomp_set_tlb_wired'),
    8: ('tlb_bad_vaddr', None),
    10: ('tlb_entry_hi', 'recomp_set_tlb_hi'),
}


@dataclass
class Instruction:
    pc: int
    word: int
    opcode: str
    assembly: str
    delay: bool
    likely: bool
    rs: int
    rt: int
    rd: int
    shift: int
    immediate: int
    gpr_read_mask: int
    gpr_write_mask: int

    @property
    def supported(self) -> bool:
        if self.opcode in ('mfc0', 'mtc0'):
            if self.rd == 12:
                return self.opcode == 'mfc0'
            if self.rd in CP0_CLOCK_REGISTERS:
                return True
            return self.rd in CP0_TLB_REGISTERS and (
                self.opcode == 'mfc0' or CP0_TLB_REGISTERS[self.rd][1] is not None)
        return self.opcode in SUPPORTED


def decode(raw: bytes, address: int) -> list[Instruction]:
    result = []
    for offset in range(0, len(raw), 4):
        word = struct.unpack_from(">I", raw, offset)[0]
        pc = address + offset
        instruction = rabbitizer.Instruction(word, pc)
        opcode = instruction.getOpcodeName() if instruction.isValid() else "invalid"
        imm = word & 0xffff
        operands = ((word >> 21) & 31, (word >> 16) & 31, (word >> 11) & 31)
        reads = writes = 0
        for r, read, written in zip(operands,
                                    (instruction.readsRs(), instruction.readsRt(), instruction.readsRd()),
                                    (instruction.modifiesRs(), instruction.modifiesRt(), instruction.modifiesRd())):
            if r and read:
                reads |= 1 << r
            if r and written:
                writes |= 1 << r
        # Rabbitizer describes the explicit destination, but JAL writes an
        # implicit link and merge loads also read the old destination value.
        if opcode == 'jal' or opcode in LINK_BRANCHES:
            writes |= 1 << 31
        if opcode in ('lwl', 'lwr', 'ldl', 'ldr') and operands[1]:
            reads |= 1 << operands[1]
        result.append(Instruction(pc, word, opcode, instruction.disassemble(),
                                  instruction.hasDelaySlot(), instruction.isBranchLikely(),
                                  *operands, (word >> 6) & 31, imm - 65536 if imm & 0x8000 else imm,
                                  reads, writes))
    return result


def cname(function: dict) -> str:
    return f"recomp_s{function['section']}_{function['vram']:08x}"


def target(instruction: Instruction) -> int:
    if instruction.opcode in ('j', 'jal'):
        return ((instruction.pc + 4) & 0xf0000000) | ((instruction.word & 0x03ffffff) << 2)
    return (instruction.pc + 4 + instruction.immediate * 4) & 0xffffffff


class FunctionRegistry(dict):
    """Cache unique cross-section targets for large sets of game overlays."""
    def __init__(self, functions: list[dict]):
        super().__init__(((f['section'], f['vram']), f) for f in functions)
        self.unique = {}
        for f in functions:
            address = f['vram']
            self.unique[address] = None if address in self.unique else f


def resolve_function(registry: dict, section: int, address: int) -> dict | None:
    if (section, address) in registry:
        return registry[(section, address)]
    if isinstance(registry, FunctionRegistry):
        return registry.unique.get(address)
    matches = [f for (s, a), f in registry.items() if a == address]
    return matches[0] if len(matches) == 1 else None


def instruction_addresses(function: dict) -> set[int]:
    return set(function.get('instruction_addresses',
                            range(function['vram'], function['vram'] + function['size'], 4)))


def decode_function(rom: bytes, function: dict) -> list[Instruction]:
    if 'instruction_addresses' not in function:
        return decode(rom[function['rom_offset']:function['rom_offset'] + function['size']], function['vram'])
    result = []
    for pc in function['instruction_addresses']:
        offset = function['rom_offset'] + pc - function['vram']
        result.extend(decode(rom[offset:offset + 4], pc))
    return result


def analyze(function: dict, instructions: list[Instruction], registry: dict, fpu_fr: int = 0) -> list[dict]:
    errors = []
    addresses = instruction_addresses(function)
    transfers = {t['pc']: t for t in function.get('indirect_transfers', [])}
    registered_calls = {site['pc']: site for site in function.get('registered_direct_calls', [])}
    for site in function.get('registered_direct_calls', []):
        instruction = next((i for i in instructions if i.pc == site['pc']), None)
        if (instruction is None or instruction.opcode != 'jal' or instruction.word != site.get('expected_word')
                or target(instruction) != site.get('target')):
            errors.append(dict(pc=site['pc'], word=site.get('expected_word', 0), assembly='',
                               reason='invalid checked registered direct call'))
    for transfer in function.get('fallthrough_transfers', []):
        i = next((i for i in instructions if i.pc == transfer['pc']), None)
        callee = resolve_function(registry, function['section'], transfer['target'])
        if (i is None or i.delay or i.word != transfer['expected_word'] or transfer['target'] != i.pc + 4
                or callee is None):
            errors.append({'pc': transfer['pc'], 'word': transfer['expected_word'], 'assembly': '',
                           'reason': 'invalid checked function fallthrough'})
        if 'resume_after_native' in transfer and (
                transfer['resume_after_native'] is not True or not callee or callee['origin'] != 'native-replacement'
                or callee['section'] != function['section'] or 'resume_register' in transfer
                or transfer.get('resume_pc') != callee['vram'] + callee['size']):
            errors.append({'pc': transfer['pc'], 'word': transfer['expected_word'], 'assembly': '',
                           'reason': 'invalid inline native continuation'})
        if 'resume_pc' in transfer and transfer['resume_pc'] not in addresses:
            errors.append({'pc': transfer['pc'], 'word': transfer['expected_word'], 'assembly': '',
                           'reason': 'checked fallthrough continuation is not local'})
        if type(transfer.get('resume_register', 31)) is not int or not 1 <= transfer.get('resume_register', 31) < 32:
            errors.append({'pc': transfer['pc'], 'word': transfer['expected_word'], 'assembly': '',
                           'reason': 'invalid checked continuation register'})
    for index, i in enumerate(instructions):
        reason = None
        transfer = transfers.get(i.pc)
        registered = transfer and transfer.get('registered_targets') is True
        if not i.supported:
            reason = f"unsupported instruction: {i.opcode}"
        elif i.opcode == 'cache' and i.rt not in (0x01, 0x0d):
            reason = 'unsupported CACHE operation'
        elif fp_error(i, fpu_fr):
            reason = fp_error(i, fpu_fr)
        elif fpu_fr == 0 and ((i.opcode in ('ldc1', 'sdc1') and i.rt % 2)
              or (i.opcode in ('dmfc1', 'dmtc1') and i.rd % 2)):
            reason = 'FR=0 double register must be even'
        elif i.opcode == 'jalr' and i.rd != 31:
            reason = "nonstandard link register requires a local replacement"
        elif transfer and (transfer['expected_word'] != i.word
                           or transfer['kind'] not in ('jump', 'tail', 'call', 'return')
                           or (not transfer['targets'] and not registered and transfer['kind'] != 'return')
                           or (transfer['kind'] == 'return' and transfer['targets'])
                           or len(set(transfer['targets'])) != len(transfer['targets'])
                           or (registered and (transfer['kind'] != 'call' or transfer['targets']))
                           or (transfer['kind'] == 'call' and i.opcode != 'jalr')
                           or (transfer['kind'] != 'call' and (i.opcode != 'jr' or i.rs == 31))):
            reason = 'invalid checked indirect-transfer metadata'
        elif transfer and transfer['kind'] == 'return' and not (any(
                save.pc == transfer.get('save_pc') and save.pc < i.pc
                and save.word == transfer.get('expected_save_word')
                and save.opcode in ('or', 'addu') and save.rs == 31 and save.rt == 0 and save.rd == i.rs
                for save in instructions) or (
                    function.get('return_address_register') == i.rs == transfer.get('entry_register')
                    and function['vram'] == transfer.get('entry_pc')
                    and instructions[0].word == transfer.get('expected_entry_word'))):
            reason = 'invalid checked return save'
        elif transfer and any((a not in addresses if transfer['kind'] == 'jump'
                               else resolve_function(registry, function['section'], a) is None)
                              for a in transfer['targets']):
            reason = 'unresolved checked indirect-transfer target'
        elif i.opcode == 'jr' and i.rs != 31 and transfer is None:
            reason = "computed jump requires explicit jump-table targets"
        elif i.delay:
            if (index + 1 == len(instructions) or instructions[index + 1].pc != i.pc + 4
                    or instructions[index + 1].delay):
                reason = "missing delay slot or control transfer inside delay slot"
            elif i.opcode not in ('jr', 'jalr') and constant_condition(i) is not False:
                destination = target(i)
                local = destination in addresses and i.opcode != 'jal' and i.opcode not in LINK_BRANCHES
                if (not local and resolve_function(registry, function['section'], destination) is None
                        and not (i.opcode == 'jal' and i.pc in registered_calls)):
                    reason = f"unresolved target: {destination:#010x}"
                if local and destination % 4:
                    reason = "unaligned branch target"
        if reason:
            errors.append({"pc": i.pc, "word": i.word, "assembly": i.assembly, "reason": reason})
    return errors


# MIPS o32 assembly names for the generated C locals (register 30 is also s8).
GPR_NAMES = (
    'zero', 'at', 'v0', 'v1', 'a0', 'a1', 'a2', 'a3',
    't0', 't1', 't2', 't3', 't4', 't5', 't6', 't7',
    's0', 's1', 's2', 's3', 's4', 's5', 's6', 's7',
    't8', 't9', 'k0', 'k1', 'gp', 'sp', 'fp', 'ra',
)


def reg(number: int) -> str:
    return GPR_NAMES[number] if number else "UINT64_C(0)"


def context_reg(number: int) -> str:
    return f'mips_reg_{GPR_NAMES[number]}(ctx)'


def set_reg(number: int, expression: str, effectful: bool = False) -> str:
    if number == 0:
        # Discard ALU results. Loads still perform the access (MMIO may have side effects).
        return f"(void)({expression});" if effectful else ""
    return f"{reg(number)} = {expression};"


def gpr_set(function: dict, instructions: list[Instruction]) -> list[int]:
    # Immediate bits and FPU register fields are not integer registers. Only
    # cache actual GPR operands and the registers used by checked continuations.
    mask = 0
    for i in instructions:
        reads = i.gpr_read_mask
        if i.delay and i.opcode not in ('j', 'jal', 'jr', 'jalr') and constant_condition(i) is not None:
            reads = 0
        elif i.opcode == 'sltiu' and i.immediate == 0:
            reads = 0
        elif reads and not i.delay and not i.gpr_write_mask and not body(i):
            # ALU results discarded through $zero have no emitted operands.
            # Effectful loads still emit their access and keep the base GPR.
            reads = 0
        mask |= reads | i.gpr_write_mask
    regs = {r for r in range(1, 32) if mask & (1 << r)}
    if 'return_address_stack_offset' in function or function.get('unwind_calls'):
        regs.add(29)
    if not any(key in function for key in ('return_address_stack_offset', 'return_address_fpr')):
        regs.add(function.get('return_address_register', 31))
    if function.get('tail_call_continuations') or function.get('nonlocal_return_calls'):
        regs.add(31)
    regs.update(t.get('resume_register', 31)
                for t in function.get('indirect_transfers', []) + function.get('fallthrough_transfers', [])
                if ('resume_register' in t or 'resume_pc' in t) and not t.get('resume_after_native'))
    regs.discard(0)
    return sorted(regs)


def overwritten_gprs(function: dict, instructions: list[Instruction]) -> dict[int, int]:
    """GPRs overwritten before any use or synchronization after each entry PC.

    Deliberately stop at control flow, including checked fallthrough calls.
    This is a straight-line proof, not whole-function liveness: even a dead
    register must be current when a later call/return/checkpoint flushes it.
    Read-modify-write instructions and merge loads must retain their inputs.
    """
    barriers = {t['pc'] for t in function.get('fallthrough_transfers', [])}
    masks = {}
    for i in sorted(instructions, key=lambda instruction: instruction.pc, reverse=True):
        if i.delay or i.pc in barriers or i.opcode in ('break', 'syscall', 'teq'):
            masks[i.pc] = 0
        else:
            masks[i.pc] = ((i.gpr_write_mask | masks.get(i.pc + 4, 0))
                           & ~i.gpr_read_mask & ~1)
    return masks


def add_immediate(value: str, immediate: int | str) -> str:
    if isinstance(immediate, str):
        return f'{value} + (uint64_t)(int64_t)({immediate})'
    if immediate == 0:
        return value
    return f"{value} {'+' if immediate > 0 else '-'} {abs(immediate):#x}"


def signed_constant(value: int, bits: int) -> str:
    value &= (1 << bits) - 1
    if value & (1 << (bits - 1)):
        value -= 1 << bits
    return f"UINT64_C(0x{value & 0xffffffffffffffff:x})"


def memory_address(i: Instruction, immediate: str | None = None) -> str:
    if immediate is not None:
        return add_immediate(reg(i.rs), immediate)
    if i.rs == 0:
        return f"UINT32_C(0x{i.immediate & 0xffffffff:x})"
    return add_immediate(reg(i.rs), i.immediate)


def body(i: Instruction, relocated_immediate: str | None = None,
         ram_offset: str | None = None) -> str:
    op, a, b = i.opcode, reg(i.rs), reg(i.rt)
    if ram_offset is None:
        memory, loads, stores = 'runtime', LOAD_HELPERS, STORE_HELPERS
    else:
        memory, loads, stores = f'page_{i.rs}', RAM_LOAD_HELPERS, RAM_STORE_HELPERS
    imm = relocated_immediate or f"{i.immediate:#x}"
    logical_imm = f'((uint16_t)({imm}))' if relocated_immediate else f"UINT64_C(0x{i.word & 0xffff:04x})"
    destination = i.rt
    expression = None
    if op == 'nop': return ""
    if op == 'cache':
        if i.rt == 0x0d:
            # Create Dirty Exclusive translates the line address without fetching its contents.
            address = memory_address(i, relocated_immediate)
            return f'(void)recomp_ram_address(runtime, (uint32_t)({address}) & ~UINT32_C(15), 16);'
        # Index Writeback Invalidate D affects cache tags, not addressed memory.
        # Translated CPU and native backends already share coherent host RAM.
        return '/* CACHE Index Writeback Invalidate D: coherent host RAM. */'
    if op == 'break': return f'recomp_fail("MIPS BREAK {i.word >> 6 & 0xfffff}", UINT32_C(0x{i.pc:08x}));'
    if op == 'teq': return f'if ({a} == {b}) recomp_fail("MIPS TEQ {i.word >> 6 & 0x3ff}", UINT32_C(0x{i.pc:08x}));'
    if op == 'syscall': return f'recomp_fail("MIPS SYSCALL {i.word >> 6 & 0xfffff}", UINT32_C(0x{i.pc:08x}));'
    if op in ('mfc0', 'mtc0') and i.supported:
        if i.rd == 12:
            return set_reg(i.rt, 'mips_s32(recomp_cpu_read_status(runtime, ctx))')
        if i.rd in CP0_CLOCK_REGISTERS:
            name = CP0_CLOCK_REGISTERS[i.rd]
            if op == 'mfc0':
                return set_reg(i.rt, f'mips_s32(recomp_cpu_read_{name}(runtime))', effectful=True)
            return f'recomp_cpu_write_{name}(runtime, (uint32_t){b});'
        field, setter = CP0_TLB_REGISTERS[i.rd]
        if op == 'mfc0':
            return set_reg(i.rt, f'mips_s32(runtime->{field})')
        if isinstance(setter, int):
            return f'runtime->{field} = (uint32_t){b} & UINT32_C({setter:#x});'
        return f'{setter}(runtime, (uint32_t){b});'
    if op == 'tlbp': return 'recomp_tlb_probe_index(runtime);'
    if op == 'tlbr': return 'recomp_tlb_read_indexed(runtime);'
    if op == 'tlbwi': return 'recomp_tlb_write_indexed(runtime);'
    if op == 'mtc1': return f'ctx->fpr[{i.rd}] = {b};'
    if op == 'mfc1': return set_reg(i.rt, f'mips_s32(ctx->fpr[{i.rd}])')
    if op == 'cfc1': return set_reg(i.rt, 'mips_s32(ctx->fcr31)')
    if op == 'ctc1': return f'mips_fp_set_control(ctx, {b});'
    parts = op.split('.')
    if op == 'dmtc1': return f'mips_set_fpr_pair(ctx, {i.rd}, {b});'
    if op == 'dmfc1': return set_reg(i.rt, f'mips_fpr_pair(ctx, {i.rd})')
    # MOV preserves raw bits and FCR31; double moves retain the runtime FR layout.
    if op == 'mov.s': return f'ctx->fpr[{i.shift}] = ctx->fpr[{i.rd}];'
    if op == 'mov.d': return f'mips_set_fpr_pair(ctx, {i.shift}, mips_fpr_pair(ctx, {i.rd}));'
    if len(parts) >= 2 and parts[-1] in ('s', 'd', 'w', 'l'):
        fmt = f'MIPS_FP_{parts[-1].upper()}'
        if parts[0] in FP_BINARY:
            return f'mips_fp_binary(ctx, {i.shift}, {i.rd}, {i.rt}, {fmt}, MIPS_FP_{parts[0].upper()});'
        if parts[0] in FP_UNARY:
            return f'mips_fp_unary(ctx, {i.shift}, {i.rd}, {fmt}, MIPS_FP_{parts[0].upper()});'
        if parts[0] == 'c':
            return f'mips_fp_compare(ctx, {i.rd}, {i.rt}, {fmt}, {i.word & 15});'
        if parts[0] in ('cvt', 'round', 'trunc', 'ceil', 'floor'):
            mode = {'cvt': -1, 'round': 0, 'trunc': 1, 'ceil': 2, 'floor': 3}[parts[0]]
            return f'mips_fp_convert(ctx, {i.shift}, {i.rd}, {fmt}, MIPS_FP_{parts[1].upper()}, {mode});'
    if op in ('lwc1', 'swc1', 'ldc1', 'sdc1'):
        address = ram_offset if ram_offset is not None else memory_address(i, relocated_immediate)
        if op == 'lwc1': return f'ctx->fpr[{i.rt}] = {loads[4]}({memory}, {address});'
        if op == 'swc1': return f'{stores[4]}({memory}, {address}, ctx->fpr[{i.rt}]);'
        if op == 'ldc1': return f'mips_set_fpr_pair(ctx, {i.rt}, {loads[8]}({memory}, {address}));'
        return f'{stores[8]}({memory}, {address}, mips_fpr_pair(ctx, {i.rt}));'
    if op in ('lwl', 'lwr', 'ldl', 'ldr', 'swl', 'swr', 'sdl', 'sdr'):
        address = memory_address(i, relocated_immediate)
        width = 4 if op[1] == 'w' else 8
        left = 'true' if op.endswith('l') else 'false'
        if op.startswith('s'):
            return f'recomp_store_merge(runtime, {address}, {b}, {width}, {left});'
        expression = f'recomp_load_merge(runtime, {address}, {b}, {width}, {left})'
        if width == 4: expression = f'mips_s32({expression})'
        return set_reg(i.rt, expression, effectful=True)
    if op == 'lui':
        expression = (f'mips_s32((uint32_t){logical_imm} << 16)' if relocated_immediate
                      else signed_constant((i.word & 0xffff) << 16, 32))
    elif op in ('addiu', 'addi', 'daddiu'):
        expression = (f"mips_s32({add_immediate(a, relocated_immediate or i.immediate)})" if op == 'addiu'
                      else f"mips_add32({a}, {imm})" if op == 'addi' else add_immediate(a, relocated_immediate or i.immediate))
    elif op in ('addu', 'add', 'subu', 'sub', 'dadd', 'daddu', 'dsubu'):
        destination = i.rd
        sign = '+' if op in ('addu', 'add', 'dadd', 'daddu') else '-'
        # Unsigned 64-bit arithmetic followed by narrowing has the same low
        # 32 bits as narrowing both operands before the wrapping operation.
        expression = (f"mips_s32({a} {sign} {b})" if op in ('addu', 'subu')
                      else f"mips_{'add' if op == 'add' else 'sub'}32({a}, {b})" if op in ('add', 'sub')
                      else f"mips_add64({a}, {b})" if op == 'dadd'
                      else f"{a} {sign} {b}")
    elif op in ('and', 'or', 'xor', 'nor', 'andi', 'ori', 'xori'):
        operation = {'and': '&', 'or': '|', 'xor': '^', 'nor': '|', 'andi': '&', 'ori': '|', 'xori': '^'}[op]
        immediate = op.endswith('i')
        destination = i.rt if immediate else i.rd
        expression = f"{a} {operation} {logical_imm if immediate else b}"
        if op == 'nor': expression = f"~({expression})"
    elif op in ('slt', 'sltu', 'slti', 'sltiu'):
        immediate = op.startswith('slti')
        destination = i.rt if immediate else i.rd
        rhs = imm if immediate else b
        if op == 'sltiu' and i.immediate < 0:
            rhs = signed_constant(i.immediate, 16)
        expression = ('UINT64_C(0)' if op == 'sltiu' and i.immediate == 0
                      else f"{a} < {rhs}" if op.endswith('u') else f"mips_signed_less({a}, {rhs})")
    elif op in ('sll', 'srl', 'sra', 'sllv', 'srlv', 'srav', 'dsll', 'dsrl', 'dsra',
                'dsll32', 'dsrl32', 'dsra32', 'dsllv', 'dsrlv', 'dsrav'):
        destination = i.rd
        wide = op.startswith('d')
        count = f"({a} & {63 if wide else 31})" if op.endswith('v') else str(i.shift + (32 if op.endswith('32') else 0))
        if 'sra' in op: expression = f"mips_sra{64 if wide else 32}({b}, {count})"
        else:
            operation = '<<' if 'sll' in op else '>>'
            operand = f"(uint32_t){b}" if not wide and operation == '>>' else b
            expression = f"{b} {operation} {count}" if wide else f"mips_s32({operand} {operation} {count})"
    elif op in ('mfhi', 'mflo'):
        destination, expression = i.rd, f"ctx->{'hi' if op == 'mfhi' else 'lo'}"
    elif op in ('mthi', 'mtlo'): return f"ctx->{'hi' if op == 'mthi' else 'lo'} = {a};"
    elif op in ('mult', 'multu', 'div', 'divu'):
        return f"mips_{'mult' if op.startswith('mult') else 'div'}(ctx, {a}, {b}, {'false' if op.endswith('u') else 'true'});"
    elif op in ('dmult', 'dmultu', 'ddiv', 'ddivu'):
        return f"mips_{'dmult' if op.startswith('dmult') else 'ddiv'}(ctx, {a}, {b}, {'false' if op.endswith('u') else 'true'});"
    elif op in ('lb', 'lbu', 'lh', 'lhu', 'lw', 'lwu', 'ld', 'sb', 'sh', 'sw', 'sd'):
        width = {'b': 1, 'h': 2, 'w': 4, 'd': 8}[op[1]]
        address = ram_offset if ram_offset is not None else memory_address(i, relocated_immediate)
        if op.startswith('s'): return f"{stores[width]}({memory}, {address}, {b});"
        expression = f"{loads[width]}({memory}, {address})"
        if op in ('lb', 'lh', 'lw'): expression = f"mips_s{width * 8}({expression})"
    if expression is None:
        raise RecompError(f"no straight-line emitter for {op}")
    return set_reg(destination, expression, effectful=op in LOAD_OPS or op in ('add', 'addi', 'sub', 'dadd'))


def constant_condition(i: Instruction) -> bool | None:
    """Resolve only outcomes proven by register identity or the zero register."""
    op = LINK_BRANCHES.get(i.opcode, i.opcode.rstrip('l'))
    if op == 'b' or op == 'beq' and i.rs == i.rt:
        return True
    if op == 'bne' and i.rs == i.rt:
        return False
    if i.rs == 0:
        if op in ('bgez', 'blez'):
            return True
        if op in ('bltz', 'bgtz'):
            return False
    return None


def condition(i: Instruction) -> str:
    op, a, b = LINK_BRANCHES.get(i.opcode, i.opcode.rstrip('l')), reg(i.rs), reg(i.rt)
    if op == 'b': return 'true'
    if op == 'bc1t': return '(ctx->fcr31 & UINT32_C(0x800000)) != 0'
    if op == 'bc1f': return '(ctx->fcr31 & UINT32_C(0x800000)) == 0'
    if op == 'beq': return f"{a} == {b}"
    if op == 'bne': return f"{a} != {b}"
    if op in ('bltz', 'bgez'):
        return f"{'!' if op == 'bgez' else ''}mips_signed_less({a}, 0)"
    if op == 'blez': return f"mips_signed_less({a}, 0) || {a} == 0"
    if op == 'bgtz': return f"!mips_signed_less({a}, 0) && {a} != 0"
    raise RecompError(f"no branch condition for {i.opcode}")


@dataclass(frozen=True)
class DirectCallTarget:
    section: int
    symbol: str
    registry_index: int


def ram_groups(instructions: list[Instruction], entries: set[int],
               barriers: set[int]) -> dict[int, list[Instruction]]:
    """Group only adjacent memory instructions with stable GPR bases.

    No calls, arithmetic, delay slots, relocated operands or interior entries
    may cross a guard. Bound duplication and require at least two accesses per
    guard on average; singleton/sparse runs keep their existing inline helpers.
    """
    groups = {}
    pending = []
    spans = {}
    written = bases = 0

    def finish() -> None:
        if len(pending) >= 4 and len(pending) >= 2 * len(spans):
            groups[pending[0].pc] = pending.copy()

    for i in instructions:
        width = MEMORY_WIDTHS.get(i.opcode)
        eligible = width is not None and i.pc not in barriers and i.rs != 0
        low, high = spans.get(i.rs, (i.immediate, i.immediate + (width or 0)))
        conflict = ((written | i.gpr_write_mask) & (bases | (1 << i.rs))) != 0
        if pending and (not eligible or i.pc in entries or i.pc != pending[-1].pc + 4
                        or len(pending) == 16 or conflict
                        or max(high, i.immediate + (width or 0)) - min(low, i.immediate) > 256):
            finish()
            pending, spans = [], {}
            written = bases = 0
        if eligible and not i.gpr_write_mask & (1 << i.rs):
            pending.append(i)
            low, high = spans.get(i.rs, (i.immediate, i.immediate + width))
            spans[i.rs] = min(low, i.immediate), max(high, i.immediate + width)
            written |= i.gpr_write_mask
            bases |= 1 << i.rs
    finish()
    return groups


def direct_call_targets(registry: dict, hooks: dict[tuple[int, int], str],
                        selected: list[dict] | None = None) -> dict[int, DirectCallTarget]:
    # A shared guest address must retain runtime loaded-section resolution.
    counts = Counter(address for _, address in registry)
    indices = {(f['section'], f['vram']): index
               for index, f in enumerate(selected if selected is not None else registry.values())}
    return {address: DirectCallTarget(section, hooks.get((section, address), cname(function)),
                                      indices[(section, address)])
            for (section, address), function in registry.items()
            if counts[address] == 1 and (section, address) in indices}


def emit_tlb_refill_vector(raw: bytes) -> str:
    """Translate a leaf at the 32-bit UTLB vector. ERET retries the caller's access."""
    if not raw or len(raw) > 0x80 or len(raw) % 4:
        raise RecompError('invalid 32-bit TLB refill vector extent')
    instructions = decode(raw, 0x80000000)
    if instructions[-1].word != 0x42000018:
        raise RecompError('TLB refill vector must end at ERET')
    lines = ['static void refill_vector(Runtime *runtime) {']
    initialized = 0
    writes = 0
    cp0_written = set()
    for i in instructions[:-1]:
        if i.word == 0x42000006:  # TLBWR consumes the three outputs of this leaf.
            if writes or cp0_written != {2, 3, 5}:
                raise RecompError('TLB refill vector needs PageMask and both EntryLo words before TLBWR')
            lines.append('    recomp_tlb_write_random(runtime);')
            writes += 1
            continue
        if i.opcode == 'nop':
            continue
        if (writes or i.opcode not in ('mfc0', 'mtc0', 'lui', 'addiu', 'addu', 'lw', 'ori', 'srl', 'sll', 'and', 'or')
                or i.opcode == 'mfc0' and i.rd not in (4, 8) or i.opcode == 'mtc0' and i.rd not in (2, 3, 5)
                or i.gpr_read_mask & ~initialized or i.gpr_write_mask & ~((1 << 26) | (1 << 27))):
            raise RecompError(f'unsupported TLB refill vector instruction at {i.pc:#010x}: {i.assembly}')
        for n in (26, 27):
            if (i.gpr_write_mask & ~initialized) & (1 << n):
                lines.append(f'    uint64_t {reg(n)};')
        initialized |= i.gpr_write_mask
        if i.opcode == 'mtc0':
            cp0_written.add(i.rd)
        if i.opcode == 'lw':
            # This leaf runs synchronously and can only read direct-mapped page tables.
            address = memory_address(i)
            statement = set_reg(i.rt, f'mips_s32(recomp_tlb_table_word(runtime, {address}))', effectful=True)
        else:
            statement = body(i)
        lines.append('    ' + statement)
    if not writes:
        raise RecompError('TLB refill vector never installs an entry')
    lines.append('}')
    words = ', '.join(f'UINT32_C(0x{i.word:08x})' for i in instructions)
    lines.append(f'static const uint32_t refill_words[] = {{{words}}};')
    return '\n'.join(lines)


def emit_function(function: dict, instructions: list[Instruction], registry: dict,
                  yield_sites: set[int] | None = None,
                  hooks: dict[tuple[int, int], str] | None = None,
                  direct_targets: dict[int, DirectCallTarget] | None = None,
                  resume_entry: bool = False,
                  word_results: dict[int, str] | None = None,
                  word_loads: dict[int, str | tuple[int, int | None]] | None = None,
                  yield_targets: set[int] | None = None) -> str:
    log_emission('Emit %s s%s 0x%08x -> %s (%d instructions)',
                 function['name'], function['section'], function['vram'], cname(function), len(instructions),
                 verbose=True)
    safe_name = function['name'].replace('*/', '* /').replace('\n', ' ')
    gprs = gpr_set(function, instructions)
    overwritten = overwritten_gprs(function, instructions)
    written_mask = 0
    for instruction in instructions:
        written_mask |= instruction.gpr_write_mask
    written_gprs = [r for r in gprs if written_mask & (1 << r)]

    def flush(indent: str) -> list[str]:
        # Read-only locals match ctx. Calls reload all cached registers;
        # checkpoints may omit a reload only before a proven overwrite.
        return [f'{indent}{context_reg(n)} = {reg(n)};' for n in written_gprs]

    def reload(indent: str, skip_mask: int = 0) -> list[str]:
        return [f'{indent}{reg(n)} = {context_reg(n)};' for n in gprs if not skip_mask & (1 << n)]

    def around(statements: list[str], indent: str, resume: bool = True,
               skip_reload: int = 0) -> list[str]:
        # Anything here may run native code that reads or writes ctx.
        return [*flush(indent), *statements, *(reload(indent, skip_reload) if resume else [])]

    if resume_entry:
        ra_line = '    uint32_t return_address = saved_return_address;'
    elif 'return_address_stack_offset' in function:
        ra_line = (f"    uint32_t return_address = recomp_load32(runtime, "
                   f"(uint32_t){reg(29)} + UINT32_C(0x{function['return_address_stack_offset']:x}));")
    elif 'return_address_fpr' in function:
        ra_line = f"    uint32_t return_address = ctx->fpr[{function['return_address_fpr']}];"
    else:
        ra_line = f"    uint32_t return_address = (uint32_t){reg(function.get('return_address_register', 31))};"

    symbol = cname(function) + ('_live_resume' if resume_entry else '')
    arguments = ('Runtime *runtime, MipsContext *ctx, uint32_t start_pc, '
                 'uint32_t saved_return_address, uint32_t saved_entry_stack_pointer' if resume_entry
                 else 'Runtime *runtime, MipsContext *ctx')
    lines = [f"/* {safe_name} at 0x{function['vram']:08x} */",
             f"void {symbol}({arguments}) {{",
             *(['    uint64_t ' + ', '.join(f'{reg(n)} = {context_reg(n)}' for n in gprs) + ';'] if gprs else []),
             ra_line,
             "    (void)return_address; (void)runtime; (void)ctx;"]
    if resume_entry:
        lines.append('    (void)saved_entry_stack_pointer;')
    if function.get('unwind_calls'):
        lines.append('    uint32_t entry_stack_pointer = saved_entry_stack_pointer;' if resume_entry
                     else f'    uint32_t entry_stack_pointer = (uint32_t){reg(29)};')

    addresses = instruction_addresses(function)
    transfers = {t['pc']: t for t in function.get('indirect_transfers', [])}
    fallthrough_transfers = {t['pc']: t for t in function.get('fallthrough_transfers', [])}
    used_labels = set()
    if resume_entry:
        used_labels.update(f'L_{address:08x}:' for address in addresses)
        lines.append('    switch (start_pc) {')
        for address in sorted(addresses):
            lines.append(f'    case UINT32_C(0x{address:08x}): goto L_{address:08x};')
        lines.extend(['    default: recomp_fail("invalid live resume PC", start_pc);', '    }'])
    yield_sites = yield_sites or set()
    hooks = hooks or {}
    if direct_targets is None:
        direct_targets = direct_call_targets(registry, hooks)

    def location(pc: int, indent: str = '    ') -> str:
        return f"{indent}RECOMP_TRACE(ctx, UINT32_C(0x{pc:08x}));"

    def instruction_entry(pc: int, indent: str = '    ') -> str:
        return f"{indent}RECOMP_INSTRUCTION(runtime, ctx, UINT32_C(0x{pc:08x}));"

    def emit_body(instruction: Instruction, indent: str = '    ',
                  ram_offset: str | None = None) -> list[str]:
        relocated = instruction.pc in function.get('relocation_pcs', [])
        immediate = (f'(int16_t)recomp_load32(runtime, recomp_relocated_address(runtime, '
                     f'{function["section"]}, UINT32_C(0x{instruction.pc:08x})))') if relocated else None
        if word_loads and instruction.pc in word_loads:
            handler = word_loads[instruction.pc]
            if isinstance(handler, tuple):
                address, value = handler
                effective = f'(uint32_t)({memory_address(instruction)})'
                check = f'{effective} != UINT32_C(0x{address:08x})'
                if instruction.opcode == 'sw' and value is not None:
                    check += f' || (uint32_t){reg(instruction.rt)} != UINT32_C(0x{value:08x})'
                statement = f'if ({check}) recomp_fail("unexpected checked word access", {effective});'
                if instruction.opcode == 'lw' and instruction.rt:
                    statement += f'\n{indent}{reg(instruction.rt)} = mips_s32(UINT32_C(0x{value:08x}));'
            elif instruction.opcode == 'sw':
                statement = f'{handler}(runtime, {memory_address(instruction)}, (uint32_t){reg(instruction.rt)});'
            else:
                statement = f'{reg(instruction.rt)} = mips_s32({handler}(runtime, {memory_address(instruction)}));'
        else:
            statement = body(instruction, immediate, ram_offset)
        if word_results and instruction.pc in word_results:
            # The verifier restricts this to signed word results in rd.
            dst = reg(instruction.rd)
            handler = word_results[instruction.pc]
            statement += f'\n{indent}{dst} = mips_s32({handler}((int32_t){dst}));'
        if LOG_EMISSION and LOG_EMISSION_VERBOSE and ('recomp_load' in statement or 'recomp_store' in statement):
            log_emission('Memory %s s%s 0x%08x: %s -> %s',
                         function['name'], function['section'], instruction.pc, instruction.assembly, statement,
                         verbose=True)
        return [f'{indent}/* {instruction.pc:08x}: {instruction.assembly} */',
                instruction_entry(instruction.pc, indent), *([indent + statement] if statement else [])]

    def fallthrough(address: int, indent: str = '    ') -> str:
        return f'{indent}recomp_fail("fell off generated function", UINT32_C(0x{address:08x}));'

    def jump(address: int, indent: str = '    ') -> str:
        used_labels.add(f'L_{address:08x}:')
        return f'{indent}goto L_{address:08x};'

    def checked_fallthrough(checked: dict, indent: str) -> list[str]:
        code = emit_call(checked['target'], indent, resume='resume_pc' in checked)
        if 'resume_pc' in checked:
            resume = checked['resume_pc']
            if not checked.get('resume_after_native'):
                link = reg(checked.get('resume_register', 31))
                code.extend([f'{indent}if ((uint32_t){link} != UINT32_C(0x{resume:08x}))',
                             f'{indent}    recomp_fail("checked continuation return mismatch", (uint32_t){link});'])
            code.append(jump(resume, indent))
        else:
            code.append(indent + 'return;')
        return code

    def log_call(address: int, kind: str) -> None:
        if not LOG_EMISSION or not LOG_EMISSION_VERBOSE:
            return
        callee = resolve_function(registry, function['section'], address)
        if callee is None:
            log_emission('%s %s s%s 0x%08x -> 0x%08x (resolved by recomp_lookup at runtime)',
                         kind, function['name'], function['section'], i.pc, address, verbose=True)
            return
        handler = hooks.get((callee['section'], callee['vram']))
        log_emission('%s %s s%s 0x%08x -> %s s%s 0x%08x -> %s (%s; %s)',
                     kind, function['name'], function['section'], i.pc,
                     callee['name'], callee['section'], address, handler or cname(callee),
                     'native hook' if handler else 'generated function',
                     'known function entry' if address in direct_targets else 'via recomp_lookup', verbose=True)

    def emit_call(address: int, indent: str = '        ', resume: bool = True) -> list[str]:
        # Resuming callers reload locals: the callee may have changed any GPR.
        direct = direct_targets.get(address)
        if direct is not None:
            if (direct.section, address) in hooks:
                call = [f"{indent}recomp_prepare_direct_call(runtime, UINT32_C(0x{address:08x}), {direct.section});",
                        f"{indent}{direct.symbol}(runtime, ctx);"]
            else:
                # Normal Release calls have a fixed compiled symbol. Preserve
                # the shared dispatch path for Debug registry replacements and
                # canonical address remapping; both can select another body.
                call = [f'{indent}#ifndef RECOMP_DEBUG',
                        f'{indent}if (!runtime->canonical_function_address) {{',
                        f'{indent}    recomp_prepare_direct_call(runtime, UINT32_C(0x{address:08x}), {direct.section});',
                        f'{indent}    {direct.symbol}(runtime, ctx);',
                        f'{indent}}} else',
                        f'{indent}#endif',
                        f'{indent}{{',
                        f'{indent}    recomp_call_generated(runtime, ctx, &recomp_functions[{direct.registry_index}]);',
                        f'{indent}}}']
        else:
            call = [f"{indent}recomp_call_at(runtime, ctx, UINT32_C(0x{address:08x}), UINT32_C(0x{i.pc:08x}), {function['section']});"]
        return around(call, indent, resume)

    def transfer(address: int, indent: str = '        ') -> list[str]:
        continuation = next((c for c in function.get('tail_call_continuations', []) if c['pc'] == i.pc), None)
        if continuation:
            resume = continuation['resume_pc']
            return [*emit_call(address, indent),
                    f'{indent}if ((uint32_t){reg(31)} != UINT32_C(0x{resume:08x}))',
                    f'{indent}    recomp_fail("checked continuation return mismatch", (uint32_t){reg(31)});',
                    jump(resume, indent)]
        if address in addresses:
            checkpoint = []
            if address <= i.pc:
                # A priority-zero thread can park after executing an empty
                # loop or a loop whose only call is the bound osYieldThread.
                idle_loop = False
                if slot.word == 0 and (i.opcode == 'j' or i.word >> 16 == 0x1000):
                    idle_loop = address == i.pc
                    if address == i.pc - 8 and index >= 2 and yield_targets and not function.get('relocatable'):
                        call, delay = instructions[index - 2:index]
                        idle_loop = (call.pc == address and call.opcode == 'jal' and delay.pc == address + 4
                                     and delay.word == 0 and target(call) in yield_targets
                                     and call.pc not in function.get('relocation_pcs', []))
                force_yield = 'true' if i.pc in yield_sites else 'false'
                log_emission('Checkpoint %s s%s 0x%08x -> 0x%08x: force_yield=%s',
                             function['name'], function['section'], i.pc, address, force_yield, verbose=True)
                # The decision never observes ctx or yields. Save every written
                # GPR before yielding. On resume, omit only reloads proven to
                # be overwritten before use or another synchronization point.
                nested = indent + '    '
                service = [nested + 'runtime->checkpoint(runtime);']
                if idle_loop:
                    resume_pc = f'UINT32_C(0x{address:08x})'
                    if function.get('relocatable'):
                        resume_pc = f'recomp_relocated_address(runtime, {function["section"]}, {resume_pc})'
                    yield_section = -1 if address == i.pc else direct_targets[target(call)].section
                    service = [f'{nested}ctx->pc = {resume_pc};', f'{nested}recomp_idle_checkpoint(runtime, {yield_section});']
                checkpoint = [f'{indent}if (recomp_checkpoint_due(runtime, {force_yield})) {{',
                              *around(service, nested,
                                      skip_reload=overwritten.get(address, 0)),
                              f'{indent}}}']
            return [*checkpoint, jump(address, indent)]
        log_call(address, 'Tail/branch call')
        return [location(i.pc, indent), *emit_call(address, indent, resume=False), f"{indent}return;"]

    prologue = lines
    blocks = []
    delay_slots = {i.pc + 4 for i in instructions if i.delay}
    for index, i in enumerate(instructions):
        lines = [f"L_{i.pc:08x}:"]
        blocks.append((i.pc, lines))
        if not i.delay:
            lines.extend(emit_body(i))
            checked = fallthrough_transfers.get(i.pc)
            if checked:
                lines.extend(checked_fallthrough(checked, '    '))
            elif i.pc + 4 in addresses:
                if index + 1 == len(instructions) or instructions[index + 1].pc != i.pc + 4:
                    lines.append(jump(i.pc + 4))
            else:
                lines.append(fallthrough(i.pc))
            continue

        slot = instructions[index + 1]
        lines.append(f"    /* {i.pc:08x}: {i.assembly} */")
        lines.append(instruction_entry(i.pc))
        lines.append('    {')
        if i.opcode in LINK_BRANCHES:
            known = constant_condition(i)
            # VR4300 links unconditionally, even on a not-taken likely branch.
            # Capture the predicate before writing ra (rs may itself be ra).
            if known is None:
                lines.append(f'        bool take_branch = {condition(i)};')
            ra = (f'mips_s32(recomp_relocated_address(runtime, {function["section"]}, UINT32_C(0x{i.pc+8:08x})))'
                  if function.get('relocatable') else signed_constant(i.pc + 8, 32))
            lines.append('        ' + set_reg(31, ra))
            if not i.likely:
                lines.extend(emit_body(slot, '        '))
            if known is not False:
                indent = '        ' if known is True else '            '
                if known is None:
                    lines.append('        if (take_branch) {')
                if i.likely:
                    lines.extend(emit_body(slot, indent))
                lines.extend([location(i.pc, indent), *emit_call(target(i), indent)])
                if known is None:
                    lines.append('        }')
            lines.append(jump(i.pc + 8, '        ') if i.pc + 8 in addresses
                         else fallthrough(i.pc, '        '))
            lines.append('    }')
            continue
        if i.opcode not in ('j', 'jal', 'jr', 'jalr'):
            known = constant_condition(i)
            if known is True:
                lines.extend(emit_body(slot, '        '))
                lines.extend(transfer(target(i)))
                lines.append('    }')
                continue
            if known is None:
                lines.append(f"        if ({condition(i)}) {{")
                lines.extend(emit_body(slot, '            '))
                lines.extend(transfer(target(i), '            '))
                lines.append('        }')
            if not i.likely:
                lines.extend(emit_body(slot, '        '))
            checked = fallthrough_transfers.get(slot.pc)
            if checked:
                lines.extend(checked_fallthrough(checked, '        '))
            else:
                lines.append(jump(i.pc + 8, '        ') if i.pc + 8 in addresses
                             else fallthrough(i.pc, '        '))
            lines.append('    }')
            continue

        if i.opcode in ('jr', 'jalr'):
            # Read the target before the delay slot can change the source register.
            lines.append(f"        uint32_t destination = (uint32_t){reg(i.rs)};")
        relocated_jal = i.opcode == 'jal' and i.pc in function.get('relocation_pcs', [])
        if relocated_jal:
            # A loader may bind this J26 import after generation. Fetch the
            # relocated instruction before executing its original delay slot.
            lines.extend([f'        uint32_t call_pc = recomp_relocated_address(runtime, {function["section"]}, UINT32_C(0x{i.pc:08x}));',
                          '        uint32_t call_word = recomp_load32(runtime, call_pc);',
                          '        if ((call_word >> 26) != 3)',
                          '            recomp_fail("relocated call opcode mismatch", call_pc);',
                          '        uint32_t destination = ((call_pc + 4) & UINT32_C(0xf0000000)) | ((call_word & UINT32_C(0x03ffffff)) << 2);'])
        if i.opcode in ('jal', 'jalr'):
            ra = (f'mips_s32(recomp_relocated_address(runtime, {function["section"]}, UINT32_C(0x{i.pc+8:08x})))'
                  if function.get('relocatable') else signed_constant(i.pc + 8, 32))
            lines.append('        ' + set_reg(31 if i.opcode == 'jal' else i.rd, ra))
        lines.extend(emit_body(slot, '        '))
        checked = transfers.get(i.pc)

        if i.opcode in ('jr', 'jalr') or relocated_jal:
            kind = 'RECOMP_EDGE_RELOCATED_CALL' if relocated_jal else 'RECOMP_EDGE_CALL'
            if i.opcode == 'jr':
                if not checked or checked['kind'] == 'return':
                    kind = 'destination == return_address ? RECOMP_EDGE_RETURN : RECOMP_EDGE_JUMP'
                else:
                    kind = 'RECOMP_EDGE_' + checked['kind'].upper()
            lines.append(f'        RECOMP_EDGE(runtime, {function["section"]}, UINT32_C(0x{i.pc:08x}), destination, {kind});')

        if i.opcode == 'jr' and checked and checked['kind'] == 'return':
            lines.extend(flush('        '))
            lines.extend(['        if (destination != return_address)',
                          '            recomp_fail("checked return target mismatch", destination);',
                          '        return;'])
        elif i.opcode == 'jr' and checked:
            destination = ('recomp_canonical_function_address(runtime, destination)'
                           if function.get('relocatable') else 'destination')
            lines.append(f'        switch ({destination}) {{')
            for address in checked['targets']:
                lines.append(f'        case UINT32_C(0x{address:08x}):')
                if checked['kind'] == 'jump':
                    lines.extend(transfer(address, '            '))
                else:
                    log_call(address, 'Checked indirect tail target')
                    lines.extend([location(i.pc, '            '),
                                  *emit_call(address, '            ', resume=False), '            return;'])
            lines.append('        default:')
            lines.extend(flush('            '))
            saved_sp = 'entry_stack_pointer' if function.get('unwind_calls') else '(uint32_t)mips_reg_sp(ctx)'
            lines.extend([f'            recomp_live_checked_jump(runtime, ctx, destination, UINT32_C(0x{i.pc:08x}),'
                          f'                                     {function["section"]}, return_address, {saved_sp});',
                          '            return;', '        }'])
        elif i.opcode == 'jr':
            if i.rs != 31:
                log_emission('Indirect tail %s s%s 0x%08x: %s -> recomp_lookup(runtime, destination)',
                             function['name'], function['section'], i.pc, i.assembly, verbose=True)
            # Flush before the branch: both the lookup-tail and the return path leave the function.
            lines.extend(flush('        '))
            saved_sp = 'entry_stack_pointer' if function.get('unwind_calls') else '(uint32_t)mips_reg_sp(ctx)'
            lines.extend(['        if (destination != return_address) {',
                          location(i.pc, '            '),
                          f'            recomp_live_indirect_jump(runtime, ctx, destination, UINT32_C(0x{i.pc:08x}),',
                          f'                                      {function["section"]}, return_address, {saved_sp});',
                          '        }', '        return;'])
        elif i.opcode in ('jal', 'jalr'):
            if checked and not checked.get('registered_targets'):
                destination = ('recomp_canonical_function_address(runtime, destination)'
                               if function.get('relocatable') else 'destination')
                lines.append(f'        switch ({destination}) {{')
                for address in checked['targets']:
                    log_call(address, 'Checked indirect call target')
                    lines.extend([f'        case UINT32_C(0x{address:08x}):', location(i.pc, '            '),
                                  *emit_call(address, '            '), '            break;'])
                lines.append('        default:')
                lines.extend(flush('            '))
                lines.extend([f'            recomp_live_checked_call(runtime, ctx, destination, UINT32_C(0x{i.pc:08x}), {function["section"]});',
                              *reload('            '), '            break;', '        }'])
            else:
                if i.opcode == 'jalr' or relocated_jal:
                    log_emission('Indirect call %s s%s 0x%08x: %s -> recomp_lookup(runtime, destination)',
                                 function['name'], function['section'], i.pc, i.assembly, verbose=True)
                    call = around([f'        recomp_call_at(runtime, ctx, destination, UINT32_C(0x{i.pc:08x}), '
                                   f'{function["section"]});'], '        ')
                else:
                    log_call(target(i), 'Direct call')
                    call = emit_call(target(i))
                lines.extend([location(i.pc, '        '), *call])
            unwind = next((c for c in function.get('unwind_calls', []) if c['pc'] == i.pc), None)
            if unwind:
                if unwind.get('conditional'):
                    lines.append(f'        if ((uint32_t){reg(29)} > entry_stack_pointer) return;')
                else:
                    lines.extend([f'        if ((uint32_t){reg(29)} <= entry_stack_pointer)',
                                  f'            recomp_fail("checked unwind did not restore outer stack", (uint32_t){reg(29)});',
                                  '        return;'])
            if i.pc in function.get('nonlocal_return_calls', []):
                lines.append(f'        if ((uint32_t){reg(31)} == return_address) return;')
            lines.append(jump(i.pc + 8, '        ') if i.pc + 8 in addresses
                         else fallthrough(i.pc, '        '))
        elif i.opcode == 'j':
            lines.extend(transfer(target(i)))
        lines.append('    }')

    # Wait until all transfers have registered their destinations. An interior
    # label (including a live-resume PC) must never bypass a group's guard.
    entries = {int(label[2:-1], 16) for label in used_labels}
    barriers = delay_slots | {i.pc for i in instructions if i.delay}
    barriers.update(function.get('relocation_pcs', []))
    barriers.update(word_loads or ())
    barriers.update(fallthrough_transfers)
    barriers.update(i.pc for index, i in enumerate(instructions)
                    if i.pc + 4 not in addresses or index + 1 == len(instructions)
                    or instructions[index + 1].pc != i.pc + 4)
    groups = {} if resume_entry else ram_groups(instructions, entries, barriers)
    grouped_pcs = {i.pc for group in groups.values() for i in group}
    block_by_pc = dict(blocks)

    def emit_ram_group(group: list[Instruction]) -> list[str]:
        accesses = {}
        for i in group:
            accesses.setdefault(i.rs, []).append((i.immediate, MEMORY_WIDTHS[i.opcode]))
        starts = {}
        guards = []
        code = [block_by_pc[group[0].pc][0], '    {',
                '        #if RECOMP_LITTLE_ENDIAN_HOST && !defined(RECOMP_DEBUG)']
        for r, operands in accesses.items():
            # An aligned widest operand also aligns every narrower operand
            # whose displacement differs by a multiple of its width.
            anchor, alignment = max(operands, key=lambda operand: operand[1])
            if any((offset - anchor) % width for offset, width in operands):
                return [line for i in group for line in block_by_pc[i.pc]]
            low = starts[r] = min(offset for offset, _ in operands)
            high = max(offset + width for offset, width in operands)
            code.append(f'        uint32_t address_{r} = (uint32_t)({add_immediate(reg(r), low)});')
            code.append(f'        uint8_t *page_{r} = recomp_ram_page(runtime, address_{r});')
            code.append(f'        uint32_t ram_{r} = address_{r} & (RECOMP_RAM_PAGE_SIZE - 1);')
            guards.append(f'page_{r} && ram_{r} <= RECOMP_RAM_PAGE_SIZE - {high - low}')
            if alignment > 1:
                guards.append(f'(ram_{r} & {alignment - 1}) == {(low - anchor) % alignment}')
        code.append('        if (' + ' && '.join(guards) + ') {')
        for i in group:
            offset = add_immediate(f'ram_{i.rs}', i.immediate - starts[i.rs])
            code.extend(emit_body(i, '            ', offset))
        code.extend(['        } else', '        #endif', '        {'])
        for i in group:
            code.extend('        ' + line for line in block_by_pc[i.pc][1:])
        code.extend(['        }', '    }'])
        return code

    lines = prologue
    for pc, block in blocks:
        # Transfers already execute their slot inline and leave via return/goto.
        # Keep a standalone copy only when another path explicitly enters it.
        if pc not in delay_slots or f'L_{pc:08x}:' in used_labels:
            if pc in groups:
                lines.extend(emit_ram_group(groups[pc]))
            elif pc not in grouped_pcs:
                lines.extend(block)
    if not instructions:
        lines.append(fallthrough(function['vram']))
    lines.append('}')
    # Only control-flow destinations need labels.
    return '\n'.join(line for line in lines if not line.startswith('L_') or line in used_labels)
