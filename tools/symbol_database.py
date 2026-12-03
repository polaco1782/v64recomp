"""Shared SDK symbol information and independently verified native replacements."""
from __future__ import annotations

import json
from pathlib import Path
import re

from common import RecompError

DATABASE = Path(__file__).with_name('symbols.json')


def integer(value, label: str, maximum: int = 0xffffffff) -> int:
    if type(value) is not int or not 0 <= value <= maximum:
        raise RecompError(f'invalid {label}: expected an unsigned integer')
    return value


def name(value, label: str = 'symbol') -> str:
    if not isinstance(value, str) or not value or len(value) > 1024 or not value.isprintable():
        raise RecompError(f'invalid {label}')
    return value


def body_identity(record: dict) -> dict:
    size = integer(record.get('body_size'), 'native body size')
    words = record.get('expected_words')
    digest = record.get('sha256')
    if (not isinstance(words, list) or not words or size % 4 or size < len(words) * 4
            or not isinstance(digest, str) or not re.fullmatch(r'[0-9a-f]{64}', digest)):
        raise RecompError('invalid complete-body native fingerprint')
    words = [integer(w, 'native instruction word') for w in words]
    return dict(body_size=size, sha256=digest, expected_words=words)


def normalize_rom_locations(locations: list) -> list[dict]:
    if not isinstance(locations, list) or not locations:
        raise RecompError('native ROM locations must be a nonempty list')
    keys = set()
    for location in locations:
        if not isinstance(location, dict) or set(location) != {'rom_sha1', 'section', 'vram'}:
            raise RecompError('native ROM location requires a cartridge SHA-1, section and address')
        digest = location['rom_sha1']
        section = name(location['section'], 'native ROM section')
        address = integer(location['vram'], 'native ROM address')
        key = (digest, section, address)
        if not isinstance(digest, str) or not re.fullmatch(r'[0-9a-f]{40}', digest) or address % 4 or key in keys:
            raise RecompError('invalid or duplicate native ROM location')
        keys.add(key)
    return [dict(rom_sha1=digest, section=section, vram=address) for digest, section, address in sorted(keys)]


def matches_rom_location(signature: dict, rom_sha1: str | None, section: str, address: int) -> bool:
    locations = signature.get('rom_locations')
    return locations is None or dict(rom_sha1=rom_sha1, section=section, vram=address) in locations


def local_jump_targets(record: dict, size: int) -> list[int]:
    targets = record['local_jump_targets']
    if not isinstance(targets, list) or not targets or len(targets) > size // 4:
        raise RecompError('local jump targets must be a nonempty list within the body')
    for offset in targets:
        if integer(offset, 'local jump target') >= size or offset % 4:
            raise RecompError('local jump target outside signature body')
    return targets


def checked_skip_return(handler, value):
    if handler != 'recomp_os_skip' or not (value in ('zero', 'a1') or
                                           type(value) is int and -(1 << 31) <= value < (1 << 31)):
        raise RecompError('invalid skipped OS return value')
    return value


def normalize_native(record: dict) -> dict:
    if not isinstance(record, dict):
        raise RecompError('invalid native signature')
    if set(record) - {'handler', 'body_size', 'sha256', 'expected_words', 'notes', 'address_offsets', 'jal_callees',
                      'local_jump_targets', 'jal_body', 'jal_offsets', 'callee_function', 'callee_functions', 'allow_boot_callees',
                      'alternate_entry', 'skip_return', 'callee_return', 'rom_locations'}:
        raise RecompError('unknown native signature fields')
    handler = record.get('handler')
    if not isinstance(handler, str) or not re.fullmatch(r'[A-Za-z_][A-Za-z_0-9]*', handler):
        raise RecompError('invalid native handler')
    result = dict(handler=handler, **body_identity(record))
    size = result['body_size']
    if 'rom_locations' in record:
        result['rom_locations'] = normalize_rom_locations(record['rom_locations'])
    if 'skip_return' in record:
        result['skip_return'] = checked_skip_return(handler, record['skip_return'])
    if 'alternate_entry' in record:
        entry = record['alternate_entry']
        if not isinstance(entry, dict) or set(entry) != {'offset', 'handler'}:
            raise RecompError('alternate native entry requires a body offset and handler')
        offset = integer(entry['offset'], 'alternate native entry offset')
        if not 0 < offset < size or offset % 4 or not isinstance(entry['handler'], str) or not re.fullmatch(
                r'[A-Za-z_][A-Za-z_0-9]*', entry['handler']):
            raise RecompError('invalid alternate native entry')
        result['alternate_entry'] = dict(offset=offset, handler=entry['handler'])
    if 'jal_body' in record:
        callee = record['jal_body']
        if not isinstance(callee, dict) or set(callee) - {'body_size', 'sha256', 'address_offsets'} or not {'body_size', 'sha256'} <= set(callee):
            raise RecompError('native JAL requires a complete callee fingerprint')
        callee_size = integer(callee['body_size'], 'native callee size')
        if (not callee_size or callee_size % 4 or not isinstance(callee['sha256'], str)
                or not re.fullmatch(r'[0-9a-f]{64}', callee['sha256'])):
            raise RecompError('invalid native callee fingerprint')
        result['jal_body'] = dict(body_size=callee_size, sha256=callee['sha256'])
        if 'address_offsets' in callee:
            pair = callee['address_offsets']
            if (not isinstance(pair, list) or len(pair) != 2 or pair[0] == pair[1] or
                    any(type(i) is not int or not 0 <= i < callee_size or i % 4 for i in pair)):
                raise RecompError('invalid native callee address offsets')
            result['jal_body']['address_offsets'] = pair
    if 'local_jump_targets' in record:
        result['local_jump_targets'] = local_jump_targets(record, size)
    if 'jal_callees' in record:
        callees = record['jal_callees']
        if not isinstance(callees, list) or not callees or len(callees) > size // 4:
            raise RecompError('native JAL callees must be a nonempty list within the body')
        result['jal_callees'] = []
        for callee in callees:
            if isinstance(callee, dict) and set(callee) in ({'body_size', 'sha256'}, {'symbol', 'body_size', 'sha256'}):
                if 'symbol' in callee:
                    name(callee['symbol'], 'translated JAL callee')
                count = integer(callee['body_size'], 'guest callee body size')
                if not count or count % 4 or not isinstance(callee['sha256'], str) or not re.fullmatch(r'[0-9a-f]{64}', callee['sha256']):
                    raise RecompError('guest JAL callee requires a complete body fingerprint')
            elif isinstance(callee, dict):
                if (set(callee) != {'symbol', 'handler'} or not isinstance(callee['handler'], str)
                        or not re.fullmatch(r'[A-Za-z_][A-Za-z_0-9]*', callee['handler'])):
                    raise RecompError('native JAL callee requires a symbol and a C handler')
                callee = dict(symbol=name(callee['symbol']), handler=callee['handler'])
            else:
                callee = name(callee, 'native JAL callee')
            result['jal_callees'].append(callee)
    if 'jal_offsets' in record:
        offsets = record['jal_offsets']
        if (not isinstance(offsets, list) or not offsets or len(offsets) != len(result.get('jal_callees', []))
                or any(type(i) is not int or not 0 <= i < size or i % 4 for i in offsets)
                or offsets != sorted(set(offsets))):
            raise RecompError('native JAL offsets must identify one distinct instruction per callee')
        result['jal_offsets'] = offsets
    if 'allow_boot_callees' in record:
        if record['allow_boot_callees'] is not True or 'jal_callees' not in result:
            raise RecompError('boot callees require a checked native JAL list')
        result['allow_boot_callees'] = True
    if 'callee_function' in record:
        index = record['callee_function']
        if type(index) is not int or not 0 <= index < len(result.get('jal_callees', [])):
            raise RecompError('native callee function must index a checked JAL target')
        result['callee_function'] = index
    if 'callee_functions' in record:
        indices = record['callee_functions']
        if ('callee_function' in record or not isinstance(indices, list) or not indices or
                any(type(i) is not int or not 0 <= i < len(result.get('jal_callees', [])) for i in indices) or
                len(set(indices)) != len(indices)):
            raise RecompError('native callee functions must index distinct checked JAL targets')
        result['callee_functions'] = indices
    if 'callee_return' in record:
        index = record['callee_return']
        callbacks = result.get('callee_functions', [result.get('callee_function')])
        if type(index) is not int or index not in callbacks:
            raise RecompError('native callee return address must identify a bound callback')
        result['callee_return'] = index
    if 'address_offsets' in record:
        offsets = record['address_offsets']
        if not isinstance(offsets, list) or not offsets or len(offsets) % 2:
            raise RecompError('native address requires complete HI16/LO16 instruction pairs')
        for offset in offsets:
            integer(offset, 'native address instruction offset')
            if offset % 4 or offset >= size:
                raise RecompError('native address instruction outside signature body')
        if any(hi == lo for hi, lo in zip(offsets[::2], offsets[1::2])):
            raise RecompError('native address requires distinct HI16/LO16 instructions')
        result['address_offsets'] = offsets
    if record.get('notes'):
        if not isinstance(record['notes'], list):
            raise RecompError('native signature notes must be a list')
        result['notes'] = sorted({name(n, 'signature note') for n in record['notes']})
    return result


def normalize_inline_load(record: dict) -> dict:
    if not isinstance(record, dict):
        raise RecompError('invalid inline load signature')
    if 'rom_locations' in record:
        raise RecompError('ROM locations apply to native function replacements')
    if 'address_offsets' in record or 'jal_callees' in record or 'jal_offsets' in record or 'local_jump_targets' in record or 'jal_body' in record or 'callee_function' in record or 'callee_functions' in record or 'allow_boot_callees' in record or 'alternate_entry' in record or 'skip_return' in record or 'callee_return' in record:
        raise RecompError('inline load cannot bind a native address argument or callees')
    body = normalize_native({k: v for k, v in record.items() if k != 'sites'})
    sites = record.get('sites')
    if not isinstance(sites, list) or not sites:
        raise RecompError('inline load signature requires sites')
    words = {}
    for site in sites:
        if not isinstance(site, dict) or set(site) != {'offset', 'expected_word'}:
            raise RecompError('invalid inline load site')
        offset = integer(site['offset'], 'inline load offset')
        word = integer(site['expected_word'], 'inline load instruction')
        if offset % 4 or offset >= body['body_size'] or offset in words or word >> 26 != 0x23 or not (word >> 16 & 31):
            raise RecompError('invalid or duplicate inline lw instruction')
        words[offset] = word
    return dict(body, sites=[dict(offset=k, expected_word=v) for k, v in sorted(words.items())])


def normalize_constant_access(record: dict) -> dict:
    if not isinstance(record, dict) or set(record) != {'body_size', 'sha256', 'expected_words', 'address', 'sites'}:
        raise RecompError('invalid constant word access signature')
    result = body_identity(record)
    address = integer(record['address'], 'constant word address')
    if address % 4 or not isinstance(record['sites'], list) or not record['sites']:
        raise RecompError('invalid constant word address or sites')
    sites = []
    for site in record['sites']:
        if not isinstance(site, dict) or set(site) not in (
                {'offset', 'expected_word', 'value'}, {'offset', 'expected_word', 'discard'}):
            raise RecompError('invalid constant word access site')
        off = integer(site['offset'], 'constant access offset')
        word = integer(site['expected_word'], 'constant access instruction')
        if off % 4 or off >= result['body_size'] or word >> 26 not in (0x23, 0x2b):
            raise RecompError('invalid constant word instruction')
        if 'discard' in site:
            if site['discard'] is not True or word >> 26 != 0x2b:
                raise RecompError('only a checked word store can discard its value')
            sites.append(dict(offset=off, expected_word=word, discard=True))
        else:
            sites.append(dict(offset=off, expected_word=word, value=integer(site['value'], 'constant access value')))
    return dict(result, address=address, sites=sorted(sites, key=lambda s: s['offset']))


def normalize_sdk(record: dict, sources: dict) -> dict:
    if not isinstance(record, dict):
        raise RecompError('invalid SDK signature')
    if set(record) - {'body_size', 'crc32_prefix', 'crc32_body', 'references', 'sources'}:
        raise RecompError('unknown SDK signature fields')
    size = integer(record.get('body_size'), 'SDK body size')
    if not size or size % 4:
        raise RecompError('SDK body size must be a positive multiple of four')
    prefix = integer(record.get('crc32_prefix'), 'SDK prefix CRC')
    body = integer(record.get('crc32_body'), 'SDK body CRC')
    source_ids = record.get('sources')
    if (not isinstance(source_ids, list) or not source_ids
            or any(not isinstance(s, str) or s not in sources for s in source_ids)):
        raise RecompError('SDK signature references an unknown source')
    references = record.get('references')
    if not isinstance(references, list):
        raise RecompError('SDK references must be a list')
    grouped = {}
    for reference in references:
        if not isinstance(reference, list) or len(reference) != 3:
            raise RecompError('invalid SDK relocation record')
        kind, target, offsets = reference
        if kind not in ('hi16', 'lo16', 'targ26'):
            raise RecompError('unknown SDK relocation kind')
        name(target, 'SDK reference target')
        if not isinstance(offsets, list) or not offsets:
            raise RecompError('SDK reference offsets must be a nonempty list')
        for offset in offsets:
            integer(offset, 'SDK reference offset')
            if offset % 4 or offset + 4 > size:
                raise RecompError('SDK reference outside its signature body')
        grouped.setdefault((kind, target), set()).update(offsets)
    return dict(body_size=size, crc32_prefix=prefix, crc32_body=body,
                references=[[kind, target, sorted(offsets)]
                            for (kind, target), offsets in sorted(grouped.items())],
                sources=sorted(set(source_ids)))


def native_key(record: dict) -> tuple:
    return (record['body_size'], record['sha256'], record['handler'], tuple(record['expected_words']))


def sdk_key(record: dict) -> tuple:
    return (record['body_size'], record['crc32_prefix'], record['crc32_body'],
            json.dumps(record['references'], separators=(',', ':')))


def reorganize(database: dict) -> dict:
    """Validate, deduplicate, sort, and rebuild library jump/call indexes."""
    if (not isinstance(database, dict) or type(database.get('format_version')) is not int
            or database['format_version'] != 1):
        raise RecompError('unsupported symbol database version')
    if set(database) != {'format_version', 'sources', 'symbols'}:
        raise RecompError('unknown or missing symbol database fields')
    sources, symbols = database.get('sources'), database.get('symbols')
    if not isinstance(sources, dict) or not isinstance(symbols, dict):
        raise RecompError('symbol database requires sources and symbols tables')
    for source_id, source in sources.items():
        name(source_id, 'source ID')
        if not isinstance(source, dict):
            raise RecompError('invalid symbol database source')
        for field in ('url', 'revision', 'sha256', 'license', 'license_sha256'):
            name(source.get(field), f'source {field}')
        for field in ('sha256', 'license_sha256'):
            if not re.fullmatch(r'[0-9a-f]{64}', source[field]):
                raise RecompError(f'invalid source {field}')
    result = {}
    native_owners = {}
    native_prefixes = {}
    inline_sites = set()
    for symbol, entry in symbols.items():
        name(symbol)
        if not isinstance(entry, dict):
            raise RecompError('invalid symbol entry')
        if set(entry) - {'entry_signatures', 'native_signatures', 'inline_load_signatures', 'constant_word_accesses', 'sdk_signatures', 'callers', 'callees'}:
            raise RecompError('unknown symbol entry fields')
        natives, sdk = {}, {}
        for field in ('entry_signatures', 'native_signatures', 'inline_load_signatures', 'constant_word_accesses', 'sdk_signatures'):
            if not isinstance(entry.get(field, []), list):
                raise RecompError(f'{field} must be a list')
        for raw in entry.get('native_signatures', []):
            record = normalize_native(raw)
            key = native_key(record)
            previous = natives.get(key)
            if previous:
                record['notes'] = sorted(set(previous.get('notes', []) + record.get('notes', [])))
                if not record['notes']:
                    del record['notes']
            natives[key] = record
            identity = (record['body_size'], record['sha256'])
            owner = (symbol, record['handler'], tuple(record.get('address_offsets', [])),
                     tuple(record.get('jal_callees', [])), tuple(record.get('local_jump_targets', [])), record.get('jal_body'),
                     record.get('callee_function'), tuple(record.get('callee_functions', [])), record.get('allow_boot_callees', False), tuple(record.get('jal_offsets', [])),
                     record.get('alternate_entry'), record.get('skip_return'), record.get('callee_return'),
                     record.get('rom_locations'))
            if identity in native_owners and native_owners[identity] != owner:
                raise RecompError('conflicting native bindings for a complete body')
            prefix = tuple(record['expected_words'])
            if identity in native_prefixes and native_prefixes[identity] != prefix:
                raise RecompError('conflicting native prefixes for a complete body')
            native_owners[identity] = owner
            native_prefixes[identity] = prefix
        inline_loads = [normalize_inline_load(raw) for raw in entry.get('inline_load_signatures', [])]
        constants = [normalize_constant_access(raw) for raw in entry.get('constant_word_accesses', [])]
        for record in inline_loads + constants:
            for site in record['sites']:
                key = (record['sha256'], site['offset'])
                if key in inline_sites:
                    raise RecompError('duplicate inline load binding for a complete body')
                inline_sites.add(key)
        roots = []
        for raw in entry.get('entry_signatures', []):
            if not isinstance(raw, dict) or set(raw) - {'body_size', 'sha256', 'expected_words', 'rom_locations', 'jal_callees', 'local_jump_targets'}:
                raise RecompError('invalid translated entry signature')
            record = body_identity(raw)
            if 'local_jump_targets' in raw:
                record['local_jump_targets'] = local_jump_targets(raw, record['body_size'])
            if 'rom_locations' in raw:
                record['rom_locations'] = normalize_rom_locations(raw['rom_locations'])
            if 'jal_callees' in raw:
                calls = raw['jal_callees']
                if not isinstance(calls, list) or not calls or any(name(s) not in symbols for s in calls):
                    raise RecompError('invalid translated entry callees')
                record['jal_callees'] = calls
            roots.append(record)
        for raw in entry.get('sdk_signatures', []):
            record = normalize_sdk(raw, sources)
            key = sdk_key(record)
            if key in sdk:
                record['sources'] = sorted(set(sdk[key]['sources'] + record['sources']))
            sdk[key] = record
        if natives or inline_loads or constants or sdk or roots:
            organized = {}
            if roots:
                organized['entry_signatures'] = sorted(roots, key=lambda r: (r['body_size'], r['sha256']))
            if natives:
                organized['native_signatures'] = [natives[k] for k in sorted(natives)]
            if constants:
                organized['constant_word_accesses'] = sorted(constants, key=lambda r: (r['body_size'], r['sha256'], r['address']))
            if inline_loads:
                organized['inline_load_signatures'] = sorted(inline_loads, key=native_key)
            if sdk:
                organized['sdk_signatures'] = [sdk[k] for k in sorted(sdk)]
            result[symbol] = organized
    callers, callees = {}, {}
    for symbol, entry in result.items():
        for signature in entry.get('native_signatures', []):
            for callee in signature.get('jal_callees', []):
                if isinstance(callee, dict) and 'symbol' in callee and 'sha256' in callee:
                    roots = result.get(callee['symbol'], {}).get('entry_signatures', [])
                    if not any(r['body_size'] == callee['body_size'] and r['sha256'] == callee['sha256'] for r in roots):
                        raise RecompError(f"missing translated callee {callee['symbol']} for {symbol}")
        for signature in entry.get('sdk_signatures', []):
            for kind, target, _ in signature['references']:
                if kind == 'targ26':
                    callers.setdefault(target, set()).add(symbol)
                    callees.setdefault(symbol, set()).add(target)
    for symbol in set(callers) | set(callees):
        entry = result.setdefault(symbol, {})
        if symbol in callers:
            entry['callers'] = sorted(callers[symbol])
        if symbol in callees:
            entry['callees'] = sorted(callees[symbol])
    return dict(format_version=1, sources=dict(sorted(sources.items())),
                symbols=dict(sorted(result.items())))


def load_database(path: Path = DATABASE) -> dict:
    def unique_keys(pairs):
        result = {}
        for key, value in pairs:
            if key in result:
                raise RecompError(f'duplicate symbol database key: {key}')
            result[key] = value
        return result

    try:
        return reorganize(json.loads(path.read_text(), object_pairs_hook=unique_keys))
    except (OSError, ValueError) as error:
        raise RecompError(f'cannot read symbol database {path}: {error}') from error


def native_signatures(database: dict) -> tuple[dict, ...]:
    """Only measured SHA-256 bodies authorize native replacements, never SDK CRCs."""
    return tuple(dict(symbol=symbol, **{k: v for k, v in record.items() if k != 'notes'})
                 for symbol, entry in database['symbols'].items()
                 for record in entry.get('native_signatures', []))


def encode_database(database: dict) -> str:
    """Keep each signature on one line and group all variants under their symbol."""
    database = reorganize(database)
    lines = ['{', '  "format_version": 1,', '  "sources": ' +
             json.dumps(database['sources'], indent=2, ensure_ascii=True).replace('\n', '\n  ') + ',',
             '  "symbols": {']
    symbols = list(database['symbols'].items())
    for index, (symbol, entry) in enumerate(symbols):
        lines.append('    ' + json.dumps(symbol) + ': {')
        fields = list(entry.items())
        for field_index, (field, value) in enumerate(fields):
            suffix = ',' if field_index + 1 < len(fields) else ''
            if field.endswith('_signatures') or field == 'constant_word_accesses':
                lines.append('      ' + json.dumps(field) + ': [')
                for item_index, item in enumerate(value):
                    lines.append('        ' + json.dumps(item, ensure_ascii=True) +
                                 (',' if item_index + 1 < len(value) else ''))
                lines.append('      ]' + suffix)
            else:
                lines.append('      ' + json.dumps(field) + ': ' + json.dumps(value) + suffix)
        lines.append('    }' + (',' if index + 1 < len(symbols) else ''))
    lines.extend(['  }', '}'])
    return '\n'.join(lines) + '\n'
