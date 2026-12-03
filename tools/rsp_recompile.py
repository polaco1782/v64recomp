"""Translate checked RSP instruction images to C11, including IMEM overlays.

Straight-line instruction blocks have native entry points at every instruction,
including delay slots and computed-jump targets. IMEM DMA binds entries only
after matching a complete range against a declared image. Execution never
decodes a guest opcode or compiles unknown RAM.
"""
from __future__ import annotations

import hashlib
import json
import struct
from pathlib import Path

from common import RecompError


VECTOR = {
    0x00: 'vmulf', 0x01: 'vmulu', 0x02: 'vrndp', 0x03: 'vmulq',
    0x04: 'vmudl', 0x05: 'vmudm', 0x06: 'vmudn', 0x07: 'vmudh',
    0x08: 'vmacf', 0x09: 'vmacu', 0x0a: 'vrndn', 0x0b: 'vmacq',
    0x0c: 'vmadl', 0x0d: 'vmadm', 0x0e: 'vmadn', 0x0f: 'vmadh',
    0x10: 'vadd', 0x11: 'vsub', 0x13: 'vabs', 0x14: 'vaddc', 0x15: 'vsubc',
    0x1d: 'vsar', 0x20: 'vlt', 0x21: 'veq', 0x22: 'vne', 0x23: 'vge',
    0x24: 'vcl', 0x25: 'vch', 0x26: 'vcr', 0x27: 'vmrg',
    0x28: 'vand', 0x29: 'vnand', 0x2a: 'vor', 0x2b: 'vnor', 0x2c: 'vxor', 0x2d: 'vnxor',
    0x30: 'vrcp', 0x31: 'vrcpl', 0x32: 'vrcph', 0x33: 'vmov',
    0x34: 'vrsq', 0x35: 'vrsql', 0x36: 'vrsqh',
}
MEMORY = ('bv', 'sv', 'lv', 'dv', 'qv', 'rv', 'pv', 'uv', 'hv', 'fv', 'wv', 'tv')
SCALE = (0, 1, 2, 3, 4, 4, 3, 3, 4, 4, 4, 4)
MAX_BLOCK_INSTRUCTIONS = 32


def number(value: int) -> str:
    return f'UINT32_C(0x{value & 0xffffffff:x})'


def instruction(word: int) -> str:
    op, rs, rt, rd, shift, fn = word >> 26, (word >> 21) & 31, (word >> 16) & 31, (word >> 11) & 31, (word >> 6) & 31, word & 63
    immediate = (word & 0xffff) - (0x10000 if word & 0x8000 else 0)
    a, b = f's->gpr[{rs}]', f's->gpr[{rt}]'

    def assign(reg: int, expression: str) -> str:
        return f's->gpr[{reg}] = {expression};' if reg else f'(void)({expression});'

    def branch(condition: str, link: bool = False) -> str:
        target = f'(at + {number(4 + immediate * 4)}) & 4095'
        if link:
            return f'bool take = {condition}; s->gpr[31] = (at + 8) & 4095; if (take) s->next_pc = {target};'
        return f'if ({condition}) s->next_pc = {target};'

    if op == 0:
        expressions = {
            0x00: f'{b} << {shift}', 0x02: f'{b} >> {shift}',
            0x03: f'(uint32_t)((int32_t){b} >> {shift})',
            0x04: f'{b} << ({a} & 31)', 0x06: f'{b} >> ({a} & 31)',
            0x07: f'(uint32_t)((int32_t){b} >> ({a} & 31))',
            0x20: f'{a} + {b}', 0x21: f'{a} + {b}', 0x22: f'{a} - {b}', 0x23: f'{a} - {b}',
            0x24: f'{a} & {b}', 0x25: f'{a} | {b}', 0x26: f'{a} ^ {b}', 0x27: f'~({a} | {b})',
            0x2a: f'(int32_t){a} < (int32_t){b}', 0x2b: f'{a} < {b}',
        }
        if fn in expressions:
            return assign(rd, expressions[fn])
        if fn == 8:
            return f's->next_pc = {a} & 4092;'
        if fn == 9:
            return f'uint32_t target = {a}; {assign(rd, "(at + 8) & 4095")} s->next_pc = target & 4092;'
        if fn == 13:
            return 'if (s->cp0[4] & 0x40) s->interrupt_pending = true; s->cp0[4] |= 3; s->halted = true;'
    elif op == 1 and rt in (0, 1, 16, 17):
        return branch(f'(int32_t){a} {">=" if rt & 1 else "<"} 0', rt >= 16)
    elif op in (2, 3):
        return ('s->gpr[31] = (at + 8) & 4095; ' if op == 3 else '') + f's->next_pc = 0x{(word << 2) & 4095:x};'
    elif op in (4, 5, 6, 7):
        if op in (4, 5) and rs == rt:
            return branch('true' if op == 4 else 'false')
        return branch({4: f'{a} == {b}', 5: f'{a} != {b}', 6: f'(int32_t){a} <= 0', 7: f'(int32_t){a} > 0'}[op])
    elif op in (8, 9, 10, 11, 12, 13, 14, 15):
        expression = {
            8: f'{a} + {number(immediate)}', 9: f'{a} + {number(immediate)}',
            10: f'(int32_t){a} < {immediate}', 11: f'{a} < {number(immediate)}',
            12: f'{a} & {number(word & 65535)}', 13: f'{a} | {number(word & 65535)}',
            14: f'{a} ^ {number(word & 65535)}', 15: number(word << 16),
        }[op]
        return assign(rt, expression)
    elif op == 16:
        if rs == 0:
            return assign(rt, f'recomp_rsp_cp0_read(s, {rd})')
        if rs == 4:
            return f'recomp_rsp_cp0_write(s, {rd}, {b});'
    elif op == 18:
        element = (word >> 7) & 15
        if word & 0x02000000:
            element = (word >> 21) & 15
            if fn == 0x37:
                return '(void)s;'
            if fn in VECTOR:
                return f'recomp_rsp_{VECTOR[fn]}(s, {shift}, {rd}, {rt}, {element});'
        elif rs == 0:
            return assign(rt, f'recomp_rsp_mfc2(s, {rd}, {element})')
        elif rs == 2:
            return assign(rt, f'recomp_rsp_cfc2(s, {rd})')
        elif rs == 4:
            return f'recomp_rsp_mtc2(s, {rd}, {element}, {b});'
        elif rs == 6:
            return f'recomp_rsp_ctc2(s, {rd}, {b});'
    elif op in (32, 33, 35, 36, 37):
        size = {32: 1, 33: 2, 35: 4, 36: 1, 37: 2}[op]
        value = f'recomp_rsp_load(s, {a} + {number(immediate)}, {size})'
        if op in (32, 33):
            value = f'(uint32_t)(int32_t)(int{size * 8}_t){value}'
        return assign(rt, value)
    elif op in (40, 41, 43):
        return f'recomp_rsp_store(s, {a} + {number(immediate)}, {b}, { {40: 1, 41: 2, 43: 4}[op]});'
    elif op in (50, 58):
        kind, element = (word >> 11) & 31, (word >> 7) & 15
        if kind < len(MEMORY):
            offset = (word & 127) - (128 if word & 64 else 0)
            return f'recomp_rsp_{"l" if op == 50 else "s"}{MEMORY[kind]}(s, {rt}, {element}, {a} + {number(offset * (1 << SCALE[kind]))});'
    return f'recomp_rsp_fault(s, "unsupported compiled RSP instruction", at, {number(word)});'


def branch_instruction(word: int) -> bool:
    op, rt, fn = word >> 26, (word >> 16) & 31, word & 63
    return (op == 0 and fn in (8, 9) or op == 1 and rt in (0, 1, 16, 17) or
            op in (2, 3, 4, 5, 6, 7))


def block_barrier(word: int) -> bool:
    # CP0 writes can halt, replace IMEM or submit RDP output. Faults are terminal
    # so no charged block contains an earlier operation that can stop execution.
    return (word >> 26 == 16 and (word >> 21) & 31 == 4 or
            word >> 26 == 0 and word & 63 == 13 or
            instruction(word).startswith('recomp_rsp_fault('))


def instruction_blocks(words: list[int]) -> list[tuple[int, ...]]:
    # Every instruction has a suffix entry. A branch destination inside a
    # straight-line sequence can therefore share the same native fall-through.
    blocks = []
    start = 0
    while start < len(words):
        end = start
        while end < len(words):
            word = words[end]
            end += 1
            if block_barrier(word):
                break
            if branch_instruction(word):
                # Include the delay slot, even when it is itself a branch or
                # barrier. Any pending transfer on entry uses the single step.
                end = min(end + 1, len(words))
                break
            if end - start >= MAX_BLOCK_INSTRUCTIONS:
                break
        blocks.append(tuple(words[start:end]))
        start = end
    return blocks


def checked_span(name: str, span: dict, rom: bytes, images: dict[str, bytes] | None, limit: int) -> bytes:
    if 'image' in span:
        if not images or span['image'] not in images or 'rom_offset' in span:
            raise RecompError('unresolved RSP source image')
        source, offset = images[span['image']], span['offset']
    else:
        source, offset = rom, span['rom_offset']
    size = span['size']
    if (type(offset) is not int or type(size) is not int or offset < 0 or
            not 1 <= size <= limit or offset + size > len(source) or
            hashlib.sha256(source[offset:offset + size]).hexdigest() != span['sha256']):
        raise RecompError(f'RSP {name} ROM fingerprint mismatch')
    return source[offset:offset + size]


def write_rsp_program(output: Path, stem: str, entries: list[dict], rom: bytes,
                      images: dict[str, bytes] | None = None) -> Path:
    sources = [(e['name'], checked_span(e['name'], e, rom, images, 65536)) for e in entries]
    dma_sizes = [e.get('dma_size', 0) for e in entries]
    return emit_program(output, sources, stem=stem, dma_sizes=dma_sizes)


def write_fixed_task(output: Path, spec: dict, bootstraps: list[dict], rom: bytes,
                     images: dict[str, bytes] | None) -> Path:
    raw = checked_span('fixed OSTask', spec['descriptor'], rom, images, 64)
    if len(raw) != 64:
        raise RecompError('fixed RSP task requires a complete OSTask')
    words = struct.unpack('>16I', raw)
    data = checked_span('fixed task data', spec['data'], rom, images, 4096)
    if (not 3 <= words[0] < 32 or words[1] or any(words[8:]) or words[7] != len(data)
            or words[5] != spec['text']['size'] or not spec['bootstraps']):
        raise RecompError('invalid fixed RSP task descriptor')
    by_name = {entry['name']: entry for entry in bootstraps}
    entries = [dict(by_name[name], dma_size=words[3]) for name in spec['bootstraps']]
    program = write_rsp_program(output, 'game_fixed_rsp', [*entries, spec['text']], rom, images)
    with program.open('a') as stream:
        stream.write('static const uint8_t task_data[] = {' + ','.join(map(str, data)) + '};\n')
        descriptor = ', '.join(hex(word) for word in words)
        stream.write('const RecompRspFixedTask game_fixed_rsp_task = {'
                     f'{{{descriptor}}}, task_data, &game_fixed_rsp_program}};\n')
    return program


def emit_program(output: Path, images: list[tuple[str, bytes]], *, stem: str = 'game_rsp',
                 dma_sizes: list[int] | None = None) -> Path:
    if not 1 <= len(images) <= 128:
        raise RecompError('invalid RSP native image count')
    words_by_image = []
    for name, raw in images:
        if not raw or len(raw) % 4 or len(raw) > 65536:
            raise RecompError(f'invalid RSP instruction image {name}')
        words_by_image.append([int.from_bytes(raw[i:i + 4], 'big') for i in range(0, len(raw), 4)])
    blocks = {}
    entries_by_image, lengths = [], []
    word_entries: dict[int, list[int]] = {}
    for image in words_by_image:
        image_entries = []
        for block in instruction_blocks(image):
            # Contiguous suffix entries allow computed jumps into a block and
            # let IMEM binding verify native fall-through after partial DMA.
            if block not in blocks:
                base = len(lengths)
                blocks[block] = base
                lengths.extend(range(len(block), 0, -1))
                for i, word in enumerate(block):
                    word_entries.setdefault(word, []).append(base + i)
            base = blocks[block]
            image_entries.extend(range(base, base + len(block)))
        entries_by_image.append(image_entries)
    if len(lengths) >= 65535:
        raise RecompError('RSP native block entry count exhausted')
    lines = ['/* Generated C11 from verified RSP images. Private ROM-derived output. */',
             '#include "rsp.h"',
             'static const uint8_t rsp_block_lengths[] = {']
    for offset in range(0, len(lengths), 32):
        lines.append(','.join(str(n) for n in lengths[offset:offset + 32]) + ',')
    lines.extend(['};',
             '/* One precompiled instruction handles partial blocks, pending',
             ' * delay slots and the exact instruction-budget boundary. */',
             'static void rsp_step(RecompRspState *s) {',
             'uint32_t at = s->pc;', 's->instruction_pc = at;',
             'if ((at & 3) || at >= 4096 || ++s->instructions > s->instruction_limit) {',
             'recomp_rsp_fault(s, "RSP execution address or instruction limit", at, 0); return; }',
             'uint16_t entry = s->native[at / 4];',
             's->pc = s->next_pc; s->next_pc = (s->next_pc + 4) & 4095;',
             'switch (entry) {', 'case RECOMP_RSP_ZERO_NOP: break;'])
    for word, entries in sorted(word_entries.items()):
        lines.extend(f'case {entry}:' for entry in entries)
        lines.append(f'{{ {instruction(word)} break; }}')
    lines.extend(['default: recomp_rsp_fault(s, "RSP executed untranslated IMEM", at, entry); break;',
                  '}', 's->gpr[0] = 0;', '}',
                  'static void rsp_run(RecompRspState *s) {', 'while (!s->halted) {',
                  'uint32_t at = s->pc;',
                  'if ((at & 3) || at >= 4096) { rsp_step(s); continue; }',
                  'uint16_t entry = s->native[at / 4];',
                  'if (entry >= sizeof(rsp_block_lengths)) { rsp_step(s); continue; }',
                  'unsigned length = rsp_block_lengths[entry];',
                  'if (s->blocks[at / 4] < length || s->next_pc != ((at + 4) & 4095) ||',
                  's->instructions > s->instruction_limit || length > s->instruction_limit - s->instructions) {',
                  'rsp_step(s); continue; }',
                  'uint32_t end = (at + 4 * length) & 4095;',
                  'uint32_t pc = end, next_pc = (end + 4) & 4095;',
                  '/* Only the final instruction may halt, fault or replace IMEM.',
                  ' * Helpers in earlier instructions must preserve that invariant. */',
                  's->instructions += length;', 'switch (entry) {'])
    for block, base in blocks.items():
        for i, word in enumerate(block):
            lines.append(f'case {base + i}: {{')
            last = i + 1 == len(block)
            operation = instruction(word)
            if last:
                lines.extend(['at = (end - 4) & 4095;', 's->instruction_pc = at;'])
            if not last and branch_instruction(word):
                # Only the delay slot follows. Its PC is sequential, while its
                # successor is the target selected here, before the slot runs.
                lines.extend(['at = (end - 8) & 4095;', operation.replace('s->next_pc', 'pc'),
                              'next_pc = (pc + 4) & 4095;'])
            else:
                lines.append(operation.replace('s->next_pc', 'next_pc'))
            lines.extend(['break;', '}'] if last else ['}', '/* fall through */'])
    lines.extend(['}', 's->pc = pc; s->next_pc = next_pc;', 's->gpr[0] = 0;', '}', '}'])
    for index, (image, entries) in enumerate(zip(words_by_image, entries_by_image)):
        lines.append(f'static const uint32_t rsp_words_{index}[] = {{')
        for offset in range(0, len(image), 8):
            lines.append(','.join(f'0x{word:08x}' for word in image[offset:offset + 8]) + ',')
        lines.extend(['};', f'static const uint16_t rsp_entries_{index}[] = {{'])
        for offset in range(0, len(image), 16):
            lines.append(','.join(str(entry) for entry in entries[offset:offset + 16]) + ',')
        lines.append('};')
    lines.append('static const RecompRspCode rsp_images[] = {')
    for index, ((name, _), image) in enumerate(zip(images, words_by_image)):
        dma_size = dma_sizes[index] if dma_sizes is not None else 0
        if type(dma_size) is not int or (dma_size and (dma_size % 8 or not len(image) * 4 <= dma_size <= 4096)):
            raise RecompError(f'invalid RSP image DMA size for {name}')
        lines.append(f'{{{json.dumps(name)}, rsp_words_{index}, rsp_entries_{index}, {len(image)}, {dma_size}}},')
    lines.extend(['};', f'const RecompRspProgram {stem}_program = {{',
                  '.images = rsp_images, .image_count = sizeof(rsp_images)/sizeof(rsp_images[0]), .run = rsp_run,',
                  '.block_lengths = rsp_block_lengths, .entry_count = sizeof(rsp_block_lengths), .step = rsp_step', '};', ''])
    path = output / f'{stem}.c'
    path.write_text('\n'.join(lines))
    return path
