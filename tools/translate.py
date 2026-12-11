#!/usr/bin/env python3
"""Validate ROM/metadata, report coverage, and emit compiled-function C."""
from __future__ import annotations

import argparse
import hashlib
from collections import Counter
import json
import os
import re
import sys
from pathlib import Path
from textwrap import indent

from common import RecompError, load_metadata, load_profile, load_rom, validate_recomp_prefix, write_json
from emit import FunctionRegistry, analyze, cname, decode_function, direct_call_targets, emit_function, instruction_addresses, log_emission, resolve_function, target
from native_hooks import resolve_native_hooks, resolve_word_load_hooks
from symbol_database import checked_skip_return


def word_binding(group, site):
    if 'address' in group:
        address = group['address']
        if type(address) is not int or not 0 <= address <= 0xffffffff or address % 4 or (
                'handler' in group or 'store_handler' in group):
            raise RecompError('invalid constant word address or handler')
        if 'discard' in site:
            if site['discard'] is not True or 'value' in site or site['expected_word'] >> 26 != 0x2b:
                raise RecompError('only a checked word store can discard its value')
            return address, None
        value = site.get('value')
        if type(value) is not int or not 0 <= value <= 0xffffffff:
            raise RecompError('invalid constant word binding')
        return address, value
    if 'discard' in site:
        raise RecompError('discarded word store requires a fixed address')
    field = 'store_handler' if site['expected_word'] >> 26 == 0x2b else 'handler'
    handler = group.get(field)
    if not isinstance(handler, str) or not re.fullmatch(r'[A-Za-z_]\w*', handler):
        raise RecompError(f'invalid word hook {field} at {site["pc"]:#010x}')
    return handler


def checked_word_hooks(groups, functions, decoded, sections, rom, replaced, *, kind):
    """Bind only instructions and local targets owned by an exact ROM function."""
    result = {}
    for group in groups:
        owners = [f for f in functions if f['vram'] == group['vram'] and sections[f['section']] == group['section']]
        if len(owners) != 1:
            raise RecompError('word hook owner missing or ambiguous')
        f = owners[0]
        key = (f['section'], f['vram'])
        raw = rom[f['rom_offset']:f['rom_offset'] + f['size']]
        if (key in replaced or f['size'] != group['size'] or hashlib.sha256(raw).hexdigest() != group['sha256']
                or not group['sites'] or (kind in ('after_call', 'result') and
                    not re.fullmatch(r'[A-Za-z_]\w*', group.get('handler', '')))):
            raise RecompError(f"invalid word hook for {f['name']}")
        instructions = {i.pc: i for i in decoded[key]}
        delay_slots = {i.pc + 4 for i in decoded[key] if i.delay}
        sites = result.setdefault(key, {})
        for site in group['sites']:
            pc = site['pc']
            i = instructions.get(pc)
            if not i or pc in sites or pc in f.get('relocation_pcs', []) or i.word != site['expected_word']:
                raise RecompError(f'invalid word hook at {pc:#010x}')
            if kind == 'after_call':
                if i.opcode != 'jal' or pc in delay_slots or target(i) != site.get('target'):
                    raise RecompError(f'invalid direct call hook at {pc:#010x}')
                sites[pc] = group['handler']
                continue
            if kind == 'branch':
                value, dest = site.get('value'), site.get('target')
                if (i.opcode != 'lw' or not i.rt or i.rt != site.get('register') or pc in delay_slots
                        or type(value) is not int or not 0 <= value <= 0xffffffff
                        or type(dest) is not int or dest <= pc or dest not in instructions or dest in delay_slots):
                    raise RecompError(f'invalid local word branch at {pc:#010x}')
                sites[pc] = (value, dest)
                continue
            if kind == 'access':
                valid = i.rt == site['register'] and (i.opcode == 'lw' and (i.rt != 0 or 'address' in group) or
                                                      i.opcode == 'sw' and ('address' in group or 'store_handler' in group))
            else:
                valid = (pc not in delay_slots and i.opcode in ('addu', 'subu', 'sll', 'sra', 'srl')
                         and i.rd == site['register'] and i.rd != 0)
            if not valid:
                raise RecompError(f'invalid word hook instruction at {pc:#010x}')
            sites[pc] = word_binding(group, site)
    return result


def transfer_sites(function, instructions, registry):
    transfers = {t['pc']: t for t in function.get('indirect_transfers', [])}
    relocated = set(function.get('relocation_pcs', ()))
    for i in instructions:
        if i.opcode not in ('jr', 'jalr') and not (i.opcode == 'jal' and i.pc in relocated):
            continue
        transfer = transfers.get(i.pc, {})
        kind = transfer.get('kind')
        if kind is None:
            kind = ('return' if i.opcode == 'jr' and i.rs == 31 else 'jump' if i.opcode == 'jr'
                    else 'relocated-call' if i.opcode == 'jal' else 'call')
        targets = []
        for pc in sorted(set(transfer.get('targets', ())) | set(transfer.get('known_targets', ()))):
            callee = resolve_function(registry, function['section'], pc)
            section = function['section'] if kind == 'jump' else callee['section'] if callee else None
            targets.append(dict(section=section, pc=pc))
        if kind == 'return':
            status = 'return'
        elif transfer.get('origin') == 'bounded-switch':
            status = 'bounded'
        elif transfer.get('targets') and not transfer.get('registered_targets'):
            status = 'checked'
        else:
            status = 'partial' if targets else 'unknown'
        yield dict(section=function['section'], function=function['vram'], pc=i.pc, kind=kind,
                   status=status, targets=targets)


def native_address_argument(rom, function, offsets):
    """Recover the linked LUI + signed displacement, including guest loader fixups."""
    parts = []
    for index, offset in enumerate(offsets):
        pc = function['vram'] + offset
        pos = function['rom_offset'] + offset
        word = int.from_bytes(rom[pos:pos + 4], 'big')
        if pc not in instruction_addresses(function) or word >> 26 not in ((0x0f,) if index == 0 else (0x09, 0x23, 0x24, 0x28, 0x2b)):
            raise RecompError(f'invalid native address instruction at {pc:#010x}')
        if pc in function.get('relocation_pcs', []):
            parts.append(f'recomp_load32(runtime, recomp_relocated_address(runtime, {function["section"]}, '
                         f'UINT32_C(0x{pc:08x})))')
        else:
            parts.append(f'UINT32_C(0x{word & 0xffff:04x})')
    return f'(({parts[0]} << 16) + (uint32_t)(int16_t){parts[1]})'


def translate(rom: bytes, metadata: dict, profile: dict, output: Path,
              names: list[str] | None = None, report_only: bool = False,
              live_mode: bool = False, *, customize_instructions=None,
              resume_function: tuple[int, int] | None = None) -> dict:
    profile = dict(profile, hooks=resolve_native_hooks(rom, profile))
    output.mkdir(parents=True, exist_ok=True)
    previous={}
    if not report_only:
        # A failed generation must not leave previous code that appears current.
        for filename in ('functions.c', 'generated.h'):
            path=output/filename
            if path.exists():previous[filename]=(path.read_bytes(),path.stat().st_atime_ns,path.stat().st_mtime_ns)
            (output / filename).unlink(missing_ok=True)
    functions = metadata['functions']
    fpu_fr = profile['game'].get('fpu_fr', 0)
    if type(fpu_fr) is not int or fpu_fr not in (0, 1):
        raise RecompError('game fpu_fr must be zero or one')
    log_emission('Start %s: %d functions, %d sections; output %s',
                 'coverage analysis' if report_only else 'translation', len(functions), len(metadata['sections']), output)
    registry = FunctionRegistry(functions)
    section_names = {s['id']: s['name'] for s in metadata['sections']}
    hooks = {}
    address_hooks = {}
    skip_returns = {}
    os_names = {}
    for hook in profile.get('hooks', []):
        if hook.get('kind') != 'replace_function':
            raise RecompError(f"hook kind not implemented: {hook.get('kind')}")
        if not re.fullmatch(r"[a-zA-Z_]\w*", hook.get('handler', '')):
            raise RecompError("hook handler must be a C identifier")
        matches = [f for f in functions if hook['symbol'] in [f['name'], *f['aliases']]]
        if len(matches) != 1:
            raise RecompError(f"hook symbol missing or ambiguous: {hook['symbol']}")
        f = matches[0]
        validate_recomp_prefix(rom, f['rom_offset'], f['vram'], f['size'], hook)
        key = (f['section'], f['vram'])
        if key in hooks:
            raise RecompError(f"duplicate hook: {hook['symbol']}")
        if hook['handler'].startswith(('recomp_os_', 'recomp_leo_')):
            os_names[key] = hook['symbol']
        if 'skip_return' in hook:
            skip_returns[key] = checked_skip_return(hook['handler'], hook['skip_return'])
            hooks[key] = cname(f)
        elif 'address_offsets' in hook or 'callee_functions' in hook:
            offsets = hook.get('address_offsets', [])
            arguments = [native_address_argument(rom, f, offsets[i:i + 2]) for i in range(0, len(offsets), 2)]
            if 'callee_return_address' in hook:
                arguments.append(f'UINT32_C(0x{hook["callee_return_address"]:08x})')
            if 'callee_address' in hook:
                target_pc, pair = hook['callee_address']
                callee = next((c for c in functions if c['section'] == f['section'] and c['vram'] == target_pc), None)
                if callee is None:
                    raise RecompError(f'undiscovered native callee at {target_pc:#x}')
                arguments.append(native_address_argument(rom, callee, pair))
            callee_keys = []
            for target_pc in hook.get('callee_functions', []):
                child = resolve_function(registry, f['section'], target_pc)
                if child is None:
                    raise RecompError(f'undiscovered native callee at {target_pc:#x}')
                guest = hook.get('guest_callees', {}).get(target_pc)
                if guest is not None and ((section_names[child['section']], child['size']) != guest
                        or child['origin'] in ('native-replacement', 'unsupported-boundary') or child['discovery_errors']):
                    raise RecompError(f'guest callee ownership mismatch at {target_pc:#x}')
                callee_keys.append((child['section'], target_pc))
            address_hooks[key] = (hook['handler'], arguments, callee_keys)
            hooks[key] = cname(f)
        else:
            hooks[key] = hook['handler']
        log_emission('Verified hook %s s%s 0x%08x (ROM 0x%08x) -> %s',
                     hook['symbol'], f['section'], f['vram'], f['rom_offset'], hook['handler'])
    boundaries = {}
    for boundary in profile.get('boundaries', []):
        if (boundary.get('kind') != 'unsupported_function' or 'vram' not in boundary
                or not isinstance(boundary.get('reason'), str) or not boundary['reason']):
            raise RecompError('unsupported boundary requires a kind and reason')
        matches = [f for f in functions if boundary['symbol'] in [f['name'], *f['aliases']]]
        if len(matches) != 1:
            raise RecompError(f"boundary symbol missing or ambiguous: {boundary['symbol']}")
        f = matches[0]; key = (f['section'], f['vram'])
        validate_recomp_prefix(rom, f['rom_offset'], f['vram'], f['size'], boundary)
        if key in hooks or key in boundaries:
            raise RecompError(f"duplicate hook/boundary: {boundary['symbol']}")
        boundaries[key] = boundary['reason']
        log_emission('Verified boundary %s s%s 0x%08x: %s',
                     f['name'], f['section'], f['vram'], boundary['reason'])
    selected = list(functions)
    if names:
        by_name = {}
        for f in functions:
            for name in set([f['name'], *f['aliases']]):
                by_name.setdefault(name, []).append(f)
        selected = []
        seen = set()
        for name in names:
            matches = by_name.get(name, [])
            if len(matches) != 1:
                raise RecompError(f"selected function missing or ambiguous: {name}")
            key = (matches[0]['section'], matches[0]['vram'])
            if key not in seen:
                selected.append(matches[0])
                seen.add(key)
        # A selected native wrapper can delegate to another generated binding.
        for f in selected:
            key = (f['section'], f['vram'])
            if key in address_hooks:
                for callee_key in address_hooks[key][2]:
                    if callee_key not in seen:
                        selected.append(registry[callee_key])
                        seen.add(callee_key)
    selected_keys = {(f['section'], f['vram']) for f in selected}
    # Wrappers retain the original translated body. Both fixed and dynamic calls
    # route through a generated thunk; the handler receives the unwrapped body.
    wrappers = {}
    for wrapper in profile.get('function_wrappers', []):
        matches = [f for f in functions if f['vram'] == wrapper['vram']
                   and section_names[f['section']] == wrapper['section']]
        if len(matches) != 1:
            raise RecompError('function wrapper entry missing or ambiguous')
        f = matches[0]; key = (f['section'], f['vram'])
        raw = rom[f['rom_offset']:f['rom_offset'] + f['size']]
        if (key in hooks or key in boundaries or key in wrappers
                or f['size'] != wrapper['size']
                or hashlib.sha256(raw).hexdigest() != wrapper['sha256']
                or not re.fullmatch(r'[a-zA-Z_]\w*', wrapper.get('handler', ''))):
            raise RecompError(f"invalid or mismatched function wrapper: {f['name']}")
        wrappers[key] = wrapper['handler']
    log_emission('Selected %d functions; decoding and checking %d functions', len(selected), len(functions))
    results, decoded, counts = [], {}, Counter()
    for index, f in enumerate(functions, 1):
        key = (f['section'], f['vram'])
        instructions = decode_function(rom, f)
        if any(t.get('registered_targets') for t in f.get('indirect_transfers', [])) and not profile.get('discovery',{}).get('allow_registered_indirect_calls'):
            raise RecompError('registered-target call metadata requires the profile policy')
        decoded[key] = instructions
        counts.update(i.opcode for i in instructions)
        errors = [] if key in hooks else ([{'pc': f['vram'], 'word': instructions[0].word, 'assembly': '',
                                          'reason': 'unsupported execution boundary: ' + boundaries[key]}] if key in boundaries
                                         else [*f.get('discovery_errors', []), *analyze(f, instructions, registry, fpu_fr)])
        if key in selected_keys and not report_only and not live_mode and key not in hooks and key not in boundaries:
            for i in instructions:
                if i.delay and i.opcode not in ('jr', 'jalr'):
                    address = target(i)
                    local = address in instruction_addresses(f) and i.opcode != 'jal'
                    callee = resolve_function(registry, f['section'], address)
                    if not local and callee and (callee['section'], callee['vram']) not in selected_keys:
                        errors.append({'pc': i.pc, 'word': i.word, 'assembly': i.assembly,
                                       'reason': f"callee not selected: {callee['name']}"})
            for transfer in f.get('fallthrough_transfers', []):
                callee=resolve_function(registry,f['section'],transfer['target'])
                if callee and (callee['section'],callee['vram']) not in selected_keys:
                    errors.append({'pc':transfer['pc'],'word':transfer['expected_word'],'assembly':'',
                                   'reason':f"fallthrough callee not selected: {callee['name']}"})
            for transfer in f.get('indirect_transfers', []):
                if transfer['kind'] == 'jump':
                    continue
                for address in transfer['targets']:
                    callee = resolve_function(registry, f['section'], address)
                    if callee and (callee['section'], callee['vram']) not in selected_keys:
                        errors.append({'pc': transfer['pc'], 'word': transfer['expected_word'], 'assembly': '',
                                       'reason': f"indirect callee not selected: {callee['name']}"})
        results.append({'name': f['name'], 'section': f['section'], 'vram': f['vram'],
                        'size': f['size'], 'selected': key in selected_keys,
                        'status': 'hooked' if key in hooks else 'boundary' if key in boundaries else 'unsupported' if errors else 'ready',
                        'errors': errors})
        if key in selected_keys:
            for error in errors:
                log_emission('Issue %s s%s 0x%08x: %s (%s)',
                             f['name'], f['section'], error['pc'], error['reason'], error.get('assembly', ''))
        if index % 100 == 0 or index == len(functions):
            log_emission('Analyzed %d/%d functions; %d instructions', index, len(functions), sum(counts.values()))
    replaced = hooks.keys() | boundaries.keys()
    word_results = checked_word_hooks(profile.get('word_result_hooks', []), functions, decoded, section_names,
                                      rom, replaced, kind='result')
    load_groups = resolve_word_load_hooks(rom, profile, functions, section_names, replaced)
    word_loads = checked_word_hooks(load_groups, functions, decoded, section_names,
                                    rom, replaced, kind='access')
    word_branches = checked_word_hooks(profile.get('local_word_branches', []), functions, decoded, section_names,
                                       rom, replaced, kind='branch')
    after_calls = checked_word_hooks(profile.get('after_call_hooks', []), functions, decoded, section_names,
                                     rom, replaced, kind='after_call')
    for key, sites in word_branches.items():
        if sites.keys() & word_loads.get(key, {}).keys():
            raise RecompError('local word branch must use the original load')
    yield_sites = {}
    checkpoints = profile.get('checkpoints', [])
    for site in checkpoints:
        pc = site['pc']
        matches = [(key, f, i) for f in functions for key in [(f['section'], f['vram'])]
                   for i in decoded[key] if i.pc == pc and ('section' not in site or site['section'] == f['section'])]
        if len(matches) != 1:
            raise RecompError(f'checkpoint missing or ambiguous: {pc:#010x}')
        key, f, i = matches[0]
        if (site.get('kind') != 'yield' or site.get('expected_word') != i.word or key in hooks or key in boundaries
                or not i.delay or i.opcode in ('jr', 'jalr', 'jal') or i.opcode not in
                ('j', 'beq', 'bne', 'blez', 'bgtz', 'bltz', 'bgez', 'beql', 'bnel', 'blezl', 'bgtzl', 'bltzl', 'bgezl', 'b')
                or target(i) > pc or target(i) not in instruction_addresses(f)):
            raise RecompError(f'invalid or mismatched yield checkpoint: {pc:#010x}')
        sites = yield_sites.setdefault(key, set())
        if pc in sites:
            raise RecompError(f'duplicate yield checkpoint: {pc:#010x}')
        sites.add(pc)
    report = {'format_version': 1, 'rom_sha1': metadata['rom_sha1'],
              'summary': dict(Counter(f['status'] for f in results)),
              'instruction_count': sum(counts.values()), 'opcodes': dict(counts),
              'metadata_issues': metadata.get('issues', []), 'functions': results,
              'code_inventory':metadata.get('code_inventory'),
              'checkpoints': checkpoints, 'generated': False}
    if customize_instructions is not None:
        report.update(customize_instructions(metadata, decoded, replaced))
    # Unlike the analysis image hash, the cartridge hash also identifies a run
    # of a game with decompressed overlays. Bind section IDs to their mappings.
    layout = [(s['id'], s['vram'], s['size'], s['sha256']) for s in metadata['sections']]
    layout_hash = hashlib.sha256(json.dumps(layout, separators=(',', ':')).encode()).hexdigest()
    report['cartridge_sha1'] = metadata.get('cartridge_sha1', metadata['rom_sha1'])
    report['section_layout_sha256'] = layout_hash
    native = hooks.keys() | boundaries.keys()
    report['transfer_sites'] = [site for f in functions if (f['section'], f['vram']) not in native
                                for site in transfer_sites(f, decoded[f['section'], f['vram']], registry)]
    report['function_wrappers'] = profile.get('function_wrappers', [])
    if word_loads:
        report['word_load_hooks'] = load_groups
    if word_results:
        report['word_result_hooks'] = profile['word_result_hooks']
    if word_branches:
        report['local_word_branches'] = profile['local_word_branches']
    if after_calls:
        report['after_call_hooks'] = profile['after_call_hooks']
    report['registered_direct_calls'] = [dict(section=f['section'], **site)
                                        for f in functions for site in f.get('registered_direct_calls', [])]
    write_json(output / 'coverage.json', report)
    log_emission('Coverage: %s; wrote %s', report['summary'], output / 'coverage.json')
    if report_only:
        return report
    if any(f['selected'] and f['errors'] and f['status'] != 'boundary' for f in results):
        raise RecompError(f"selected functions have unsupported instructions/targets; see {output / 'coverage.json'}")
    if not names and metadata.get('issues'):
        raise RecompError("unclassified bytes or unresolved discovery issues prevent full generation; see coverage report")
    if not names and boundaries:
        raise RecompError('unsupported execution boundaries prevent full generation')
    header = ['#ifndef GENERATED_RECOMP_H', '#define GENERATED_RECOMP_H', '#include "recomp.h"', '']
    source = ['/* Generated from validated MIPS bytes; do not edit. */', '#include "generated.h"', '']
    log_emission('Memory lowering uses RDRAM, mapped pages and cartridge ROM. '
                 'OS/HW services use the verified native hooks.')
    bindings = {**hooks, **{key: f'recomp_wrap_s{key[0]}_{key[1]:08x}' for key in wrappers}}
    for key in os_names:
        bindings[key] = f'recomp_named_os_s{key[0]}_{key[1]:08x}'
    direct_targets = {} if live_mode else direct_call_targets(registry, bindings, selected)
    yield_targets = {address for (section, address), handler in hooks.items()
                     if handler == 'recomp_os_yield_thread' and address in direct_targets
                     and (section, address) not in wrappers}
    for handler in sorted({handler for key in selected_keys for handler in word_results.get(key, {}).values()}):
        header.append(f'int32_t {handler}(int32_t);')
    for handler in sorted({handler for key in selected_keys for handler in after_calls.get(key, {}).values()}):
        header.append(f'void {handler}(Runtime *, const MipsContext *);')
    if skip_returns:
        header.append('void recomp_os_skip(Runtime *, MipsContext *);')
    access_declarations = set()
    for key, sites in word_loads.items():
        if key in selected_keys:
            for i in decoded[key]:
                handler = sites.get(i.pc)
                if isinstance(handler, str):
                    declaration = (f'void {handler}(Runtime *, uint32_t, uint32_t);' if i.opcode == 'sw'
                                   else f'uint32_t {handler}(Runtime *, uint32_t);')
                    access_declarations.add(declaration)
    header.extend(sorted(access_declarations))
    for f in selected:
        key = (f['section'], f['vram'])
        symbol = hooks.get(key, cname(f))
        header.append(f"void {symbol}(Runtime *, MipsContext *);")
        if key in os_names:
            # Different SDK calls can share a native implementation (e.g. cache maintenance).
            # Bind the verified name on both direct calls and registry dispatch.
            named = bindings[key]
            header.extend(['#ifdef RECOMP_DEBUG',
                           f'static inline void {named}(Runtime *rt, MipsContext *ctx) {{',
                           f'    RECOMP_NAME_OS(rt, ctx, {json.dumps(os_names[key])});',
                           f'    {symbol}(rt, ctx);', '}',
                           '#else', f'#define {named} {symbol}', '#endif'])
        if key in boundaries:
            log_emission('Emit failure boundary %s s%s 0x%08x: %s',
                         f['name'], f['section'], f['vram'], boundaries[key])
            source.append(f'void {symbol}(Runtime *runtime, MipsContext *ctx) {{\n'
                          f'    (void)runtime; (void)ctx;\n'
                          f'    RECOMP_TRACE(ctx, UINT32_C(0x{f["vram"]:08x}));'
                          f'    if (recomp_live_boundary(runtime, ctx, UINT32_C(0x{f["vram"]:08x}))) return;\n'
                          f'    recomp_fail({json.dumps(boundaries[key])}, UINT32_C(0x{f["vram"]:08x}));\n}}')
        elif key in skip_returns:
            value = skip_returns[key]
            if type(value) is int:
                result = f'mips_s32(UINT32_C(0x{value & 0xffffffff:08x}))'
            else:
                result = '0' if value == 'zero' else 'mips_s32((uint32_t)mips_reg_a1(ctx))'
            source.append(f'void {symbol}(Runtime *rt, MipsContext *ctx) {{\n'
                          f'    recomp_os_skip(rt, ctx);\n'
                          f'    mips_reg_v0(ctx) = {result};\n}}')
        elif key in address_hooks:
            handler, arguments, callee_keys = address_hooks[key]
            types = ['uint32_t'] * len(arguments) + ['RecompFunction'] * len(callee_keys)
            arguments = [*arguments, *(bindings.get(k, cname(registry[k])) for k in callee_keys)]
            parameters = ', '.join(types)
            header.append(f'void {handler}(Runtime *, MipsContext *, {parameters});')
            source.append(f'void {symbol}(Runtime *runtime, MipsContext *ctx) {{\n'
                          f'    {handler}(runtime, ctx, {", ".join(arguments)});\n}}')
        elif key in hooks:
            log_emission('Bind native hook %s s%s 0x%08x -> %s', f['name'], f['section'], f['vram'], symbol)
        else:
            source.append(emit_function(f, decoded[key], registry, yield_sites.get(key), bindings, direct_targets,
                                        word_results=word_results.get(key), word_loads=word_loads.get(key),
                                        yield_targets=yield_targets, word_branches=word_branches.get(key),
                                        after_calls=after_calls.get(key)))
            if key == resume_function:
                source.append(emit_function(f, decoded[key], registry, direct_targets={}, resume_entry=True,
                                            word_results=word_results.get(key), word_loads=word_loads.get(key),
                                            word_branches=word_branches.get(key), after_calls=after_calls.get(key)))
            if key in wrappers:
                thunk = bindings[key]
                header.extend([f'void {thunk}(Runtime *, MipsContext *);',
                               f'void {wrappers[key]}(Runtime *, MipsContext *, RecompFunction);'])
                source.append(f'void {thunk}(Runtime *runtime, MipsContext *ctx) {{\n'
                              f'    {wrappers[key]}(runtime, ctx, {cname(f)});\n}}')
    source.append('const RecompFunctionEntry recomp_functions[] = {')
    for f in selected:
        symbol = bindings.get((f['section'], f['vram']), cname(f))
        safe_name = re.sub(r'[^a-zA-Z0-9_.$]', '_', f['name'])
        source.append(f'    {{UINT32_C(0x{f["vram"]:08x}), {f["size"]}, {f["section"]}, {symbol}, "{safe_name}"}},')
    source.extend(['};', 'const size_t recomp_function_count = sizeof(recomp_functions) / sizeof(recomp_functions[0]);',
                   'const bool recomp_boot_sections[] = {' + ', '.join('true' if s['loaded_at_boot'] else 'false' for s in metadata['sections']) + '};',
                   'const size_t recomp_section_count = sizeof(recomp_boot_sections) / sizeof(recomp_boot_sections[0]);'])
    source.extend(['const RecompCodeRegion recomp_code_regions[] = {',
                   *(f'    {{UINT32_C(0x{s["vram"]:08x}), UINT32_C(0x{s["size"]:x})}},' for s in metadata['sections']),
                   '};', '#ifdef RECOMP_DEBUG', f'const char recomp_trace_layout[] = "{layout_hash}";', '#endif'])
    header.extend(['extern const RecompCodeRegion recomp_code_regions[];', '#ifdef RECOMP_DEBUG',
                   'extern const char recomp_trace_layout[];', '#endif'])
    header.extend(['extern const RecompFunctionEntry recomp_functions[];', 'extern const size_t recomp_function_count;',
                   'extern const bool recomp_boot_sections[];', 'extern const size_t recomp_section_count;', '#endif'])
    for filename,value in (('generated.h','\n'.join(header)+'\n'),('functions.c','\n\n'.join(source)+'\n')):
        path=output/filename;raw=value.encode();path.write_bytes(raw)
        # Failed generations still remove stale output. Successful identical
        # generations retain timestamps so Ninja need not rebuild the large C file.
        if filename in previous and previous[filename][0]==raw:
            os.utime(path,ns=previous[filename][1:])
    report['generated'] = True
    report['generated_function_count'] = len(selected)
    write_json(output / 'coverage.json', report)
    log_emission('Done: %d functions registered; wrote %s and %s',
                 len(selected), output / 'functions.c', output / 'generated.h')
    return report


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--profile', required=True, type=Path)
    parser.add_argument('--metadata', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--rom', type=Path)
    parser.add_argument('--function', action='append', dest='functions')
    parser.add_argument('--report-only', action='store_true')
    args = parser.parse_args()
    profile = load_profile(args.profile)
    game = profile['game']
    rom, _ = load_rom(args.rom or game['rom'], game['rom_sha1'], game['rom_size'])
    from generate_game import GAMES, PROJECT, load_generator
    path = args.profile.resolve()
    generator = None
    if path.parent.name in GAMES and path == PROJECT / 'games' / path.parent.name / 'profile.toml':
        generator = load_generator(path.parent.name)
    report = translate(rom, load_metadata(args.metadata, rom), profile, args.output, args.functions, args.report_only,
                       customize_instructions=getattr(generator, 'customize_instructions', None))
    print(f"Coverage: {report['summary']}; {report['instruction_count']} instructions")
    if report['generated']:
        print(f"Generated {report['generated_function_count']} C functions in {args.output}")
    return 0


if __name__ == '__main__':
    try:
        sys.exit(main())
    except (RecompError, OSError, ValueError, KeyError) as error:
        print(f"error: {error}", file=sys.stderr)
        sys.exit(1)
