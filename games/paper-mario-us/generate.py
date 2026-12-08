"""Emit the boot configuration for the checked US cartridge."""
from pathlib import Path


def configure_translation(rom: bytes, metadata: dict, profile: dict, output: Path) -> None:
    """Keep unconverted paths explicit while bringing up the partial port."""
    from common import write_json
    from translate import translate
    audit = translate(rom, metadata, profile, output, report_only=True)
    functions = {(f['section'], f['vram']): f for f in metadata['functions']}
    pending = []
    for function in audit['functions']:
        if function['status'] != 'unsupported':
            continue
        original = functions[function['section'], function['vram']]
        offset = original['rom_offset']
        pending.append(dict(symbol=original['name'], vram=original['vram'],
            kind='unsupported_function', reason='Paper Mario pending conversion: ' + function['errors'][0]['reason'],
            expected_words=[int.from_bytes(rom[offset:offset + 4], 'big')]))
    profile.setdefault('boundaries', []).extend(pending)
    write_json(output / 'pending-boundaries.json', dict(complete_conversion=False, boundaries=pending))


def write_config(profile: dict, metadata: dict, output: Path, startup: bool) -> None:
    game, boot = profile['game'], profile['bootstrap']
    if boot['parameters']['0x80000318'] != game['ram_size']:
        raise ValueError('IPL osMemSize must match the configured RDRAM size')
    constants = {'ENTRY': metadata['entry_vram'], 'ROM_SIZE': game['rom_size'], 'RAM_SIZE': game['ram_size']}
    constants.update({name.upper(): value for name, value in boot.items() if type(value) is int})
    lines = ['/* Generated from the pinned Paper Mario US ROM profile. */']
    lines.extend(f'#define BOOT_{name} UINT32_C(0x{value:x})' for name, value in constants.items())
    sha1 = ', '.join(f'0x{byte:02x}' for byte in bytes.fromhex(game['rom_sha1']))
    lines.append(f'static const uint8_t boot_sha1[20] = {{{sha1}}};')
    lines.append('static const uint32_t boot_parameters[][2] = {')
    lines.extend(f'    {{UINT32_C({address}), UINT32_C(0x{value:x})}},' for address, value in boot['parameters'].items())
    lines.append('};')
    lines.append('static const RecompBootLoad code_loads[] = {')
    groups = {}
    load_groups = []
    for section in metadata['sections']:
        if section['name'] in game['boot_sections']:
            continue
        group = section.get('overlay_group')
        load_groups.append(groups.setdefault(group, len(groups) + 1) if group else 0)
        lines.append(f"    {{{section['id']}, {section['vram']:#x}, {section['rom_offset']:#x}, {section['size']:#x}}},")
    lines.extend(['};', 'static const uint32_t code_load_groups[] = {' + ', '.join(map(str, load_groups)) + '};', ''])
    (output / 'game_config.h').write_text('\n'.join(lines))
