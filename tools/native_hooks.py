"""Shared, fail-closed native OS/library recognition with explicit game overrides."""
from __future__ import annotations

from functools import lru_cache
import hashlib

from common import RecompError
from symbol_database import load_database, native_signatures


@lru_cache(maxsize=1)
def catalog() -> tuple[dict, ...]:
    return native_signatures(load_database())


@lru_cache(maxsize=1)
def inline_load_catalog() -> dict:
    by_size = {}
    for symbol, entry in load_database()['symbols'].items():
        for signature in [*entry.get('inline_load_signatures', []), *entry.get('constant_word_accesses', [])]:
            by_size.setdefault(signature['body_size'], {}).setdefault(signature['sha256'], []).append(
                dict(signature, symbol=symbol))
    return by_size


def resolve_word_load_hooks(rom, profile, functions, sections, replaced):
    groups = list(profile.get('word_load_hooks', []))
    if not profile.get('native_hooks', {}).get('enabled', True):
        return groups
    # The owner stays translated. Only consider complete discovered body spans.
    catalog = inline_load_catalog()
    for f in functions:
        variants = catalog.get(f['size'])
        if not variants or (f['section'], f['vram']) in replaced:
            continue
        raw = rom[f['rom_offset']:f['rom_offset'] + f['size']]
        for signature in variants.get(hashlib.sha256(raw).hexdigest(), ()):
            prefix = b''.join(w.to_bytes(4, 'big') for w in signature['expected_words'])
            if not raw.startswith(prefix):
                raise RecompError(f"inline load signature prefix mismatch for {signature['symbol']}")
            group = dict(section=sections[f['section']], vram=f['vram'], size=f['size'],
                         sha256=signature['sha256'], symbol=signature['symbol'], sites=[])
            if 'handler' in signature:
                group['handler'] = signature['handler']
            else:
                group['address'] = signature['address']
            for site in signature['sites']:
                binding = dict(pc=f['vram'] + site['offset'], expected_word=site['expected_word'],
                               register=(site['expected_word'] >> 16) & 31)
                if 'value' in site:
                    binding['value'] = site['value']
                group['sites'].append(binding)
            groups.append(group)
    return groups


def jump_target(word, pc):
    return ((pc + 4) & 0xf0000000) | ((word & 0x03ffffff) << 2)


def jump_targets(words, address, opcode):
    return [jump_target(word, address + i * 4) for i, word in enumerate(words) if word >> 26 == opcode]


def matches_placement(signature, words, address, rom, region):
    if 'local_jump_targets' in signature:
        targets = [target - address for target in jump_targets(words, address, 2)]
        if targets != signature['local_jump_targets']:
            return False
    if 'jal_body' in signature:
        targets = jump_targets(words, address, 3)
        if len(targets) != 1:
            raise RecompError(f'expected exactly one JAL in {signature["symbol"]}')
        callee = signature['jal_body']
        offset = targets[0] - region['vram']
        if offset < 0 or offset + callee['body_size'] > region['size']:
            return False
        start = region['rom_offset'] + offset
        return hashlib.sha256(rom[start:start + callee['body_size']]).hexdigest() == callee['sha256']
    return True


def resolve_native_hooks(rom: bytes, profile: dict) -> list[dict]:
    """Recognize complete known bodies; a custom hook wins at its address.

    Prefixes only accelerate the search. Their complete body SHA-256 must match,
    including branch offsets and delay slots. Unknown variants stay translated
    unless the game's TOML explicitly supplies a checked replacement.
    """
    custom = profile.get('hooks', [])
    enabled = profile.get('native_hooks', {}).get('enabled', True)
    if type(enabled) is not bool:
        raise RecompError('native_hooks.enabled must be boolean')
    if not enabled:
        return list(custom)
    def custom_key(hook):
        address = hook.get('vram')
        if address is None:
            return None
        matches = [r for r in profile.get('discovery', {}).get('regions', [])
                   if r['vram'] <= address < r['vram'] + r['size']
                   and ('section' not in hook or hook['section'] == r['name'])]
        if len(matches) != 1:
            raise RecompError(f'native override needs a unique section at {address:#010x}')
        return matches[0]['name'], address

    custom_handlers = {custom_key(h): h['handler'] for h in custom}

    found = {}
    required_calls = {}
    alternate_entries = {}
    for region in profile.get('discovery', {}).get('regions', []):
        offset, end = region['rom_offset'], region['rom_offset'] + region['size']
        for signature in catalog():
            prefix = b''.join(w.to_bytes(4, 'big') for w in signature['expected_words'])
            position = rom.find(prefix, offset, end)
            while position != -1:
                size = signature['body_size']
                if (position % 4 == offset % 4 and position + size <= end
                        and hashlib.sha256(rom[position:position + size]).hexdigest() == signature['sha256']):
                    address = region['vram'] + position - offset
                    words = [int.from_bytes(rom[p:p + 4], 'big') for p in range(position, position + size, 4)]
                    overridden_child = ('jal_body' in signature and any(
                        (region['name'], target) in custom_handlers for target in jump_targets(words, address, 3)))
                    if overridden_child or not matches_placement(signature, words, address, rom, region):
                        position = rom.find(prefix, position + 4, end)
                        continue
                    key = (region['name'], address)
                    alternate = signature.get('alternate_entry')
                    if alternate:
                        split = alternate['offset']
                        tail_key = (region['name'], address + split)
                        if custom_handlers.get(tail_key, alternate['handler']) != alternate['handler']:
                            position = rom.find(prefix, position + 4, end)
                            continue
                        alternate_entries[key] = alternate
                    if key in found:
                        raise RecompError(f'ambiguous shared native hook at {address:#010x}')
                    found[key] = dict(symbol=signature['symbol'], vram=address, section=region['name'],
                        kind='replace_function', handler=signature['handler'],
                        expected_words=words, catalog_body_size=size)
                    if 'address_offsets' in signature:
                        found[key]['address_offsets'] = signature['address_offsets']
                    if 'address_offsets' in signature.get('jal_body', {}):
                        callee, = jump_targets(words, address, 3)
                        found[key]['callee_address'] = (callee, signature['jal_body']['address_offsets'])
                    if 'jal_callees' in signature:
                        if 'jal_offsets' in signature:
                            targets = []
                            for i in signature['jal_offsets']:
                                word = words[i // 4]
                                if word >> 26 != 3:
                                    raise RecompError(f'expected JAL at offset {i:#x} in {signature["symbol"]}')
                                targets.append(jump_target(word, address + i))
                        else:
                            targets = jump_targets(words, address, 3)
                        if len(targets) != len(signature['jal_callees']):
                            raise RecompError(f'wrong number of JAL callees for {signature["symbol"]}')
                        required_calls[key] = (list(zip(targets, signature['jal_callees'])), signature.get('allow_boot_callees', False))
                        if 'callee_function' in signature:
                            found[key]['callee_function'] = targets[signature['callee_function']]
                position = rom.find(prefix, position + 4, end)

    def matches_callee(key, required, allow_boot):
        address = key[1]
        if allow_boot and key not in found:
            # A linked boot service can be called from a later-loaded segment.
            # An overlapping mapping could dispatch to a different body.
            owners = [r['name'] for r in profile['discovery']['regions']
                      if r['vram'] <= address < r['vram'] + r['size']]
            if len(owners) != 1 or owners[0] not in profile.get('game', {}).get('boot_sections', []):
                return False
            key = (owners[0], address)
        callee = found.get(key)
        if callee is None or custom_handlers.get(key, callee['handler']) != callee['handler']:
            return False
        if isinstance(required, dict):
            return callee['symbol'] == required['symbol'] and callee['handler'] == required['handler']
        return callee['symbol'] == required

    # A byte-identical copy in another virtual segment can jump elsewhere.
    # Recheck callers until every dependent target also satisfies its own guards.
    while required_calls:
        rejected = [key for key, (calls, allow_boot) in required_calls.items()
                    if any(not matches_callee((key[0], target), symbol, allow_boot) for target, symbol in calls)]
        if not rejected:
            break
        for key in rejected:
            del found[key], required_calls[key]
    for key, alternate in alternate_entries.items():
        if key not in found:
            continue
        # The suffix is callable only when the complete shared routine matched.
        # Give each dispatch entry its own disjoint span of verified instructions.
        original = found[key]
        section, start = key
        split = alternate['offset']
        address = start + split
        if (section, address) in found:
            raise RecompError(f'ambiguous shared native entry at {address:#010x}')
        words = original['expected_words']
        found[section, address] = dict(symbol=f"{original['symbol']}_entry_{split:x}", vram=address,
            section=section, kind='replace_function', handler=alternate['handler'],
            expected_words=words[split // 4:], catalog_body_size=original['catalog_body_size'] - split)
        original.update(expected_words=words[:split // 4], catalog_body_size=split)
    # Keep the customary symbol when unique. Multiple linked copies still have
    # separate registry entries and must not produce ambiguous symbol bindings.
    names = [h['symbol'] for h in found.values()] + [h['symbol'] for h in custom]
    result = []
    for hook in custom:
        recognized = found.get(custom_key(hook))
        result.append(dict(hook, catalog_body_size=recognized['catalog_body_size']) if recognized else hook)
    for key, hook in sorted(found.items()):
        section, address = key
        if key in custom_handlers:
            continue
        if names.count(hook['symbol']) > 1:
            same_address = sum(a == address for _, a in found) > 1
            sid = next(i for i, r in enumerate(profile['discovery']['regions']) if r['name'] == section)
            suffix = f's{sid}_{address:08x}' if same_address else f'{address:08x}'
            hook = dict(hook, symbol=f'{hook["symbol"]}_native_{suffix}')
        result.append(hook)
    return result


def classify_native_bodies(rom: bytes, sections: list[dict], ranges: list[dict],
                           entries: list[dict], hooks: list[dict]) -> tuple[list[dict], list[dict]]:
    """Derive native OS/library spans from a verified complete CPU inventory.

    The stored inventory continues to describe the original ROM. Recognized
    bodies become native spans in the effective inventory, so adding a common
    signature never requires editing each game's inventory or callback roots.
    """
    bodies = sorted((h for h in hooks if 'catalog_body_size' in h), key=lambda h: h['vram'])
    result = []
    for region in ranges:
        start, end = region['vram'], region['vram'] + region['size']
        selected = [h for h in bodies if start <= h['vram'] < end
                    and h.get('section', region['section']) == region['section']]
        if not selected or region['kind'] != 'code':
            result.append(region)
            continue
        section = next(s for s in sections if s['name'] == region['section'])
        cursor = start

        def append(a, b, kind, reason):
            if a == b:
                return
            offset = section['rom_offset'] + a - section['vram']
            result.append(dict(region, vram=a, size=b - a, kind=kind, reason=reason,
                               sha256=hashlib.sha256(rom[offset:offset + b - a]).hexdigest()))

        for hook in selected:
            address, size = hook['vram'], hook['catalog_body_size']
            if address < cursor or address + size > end:
                raise RecompError('shared native body crosses inventory ownership')
            append(cursor, address, 'code', region['reason'])
            append(address, address + size, 'native_os', 'Verified shared native library: ' + hook['symbol'])
            cursor = address + size
        append(cursor, end, 'code', region['reason'])
    entries = [e for e in entries if not any(h['vram'] <= e['vram'] < h['vram'] + h['catalog_body_size'] for h in bodies)]
    return result, entries
