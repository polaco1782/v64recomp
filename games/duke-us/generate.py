"""Game-specific inputs for CMake source generation."""
from pathlib import Path
from fov_analysis import verify_fov
from input_evidence import verify_adapter_evidence, verify_input_evidence


def prepare(rom, profile, output):
    verify_fov(rom, profile)
    verify_input_evidence(rom, profile)
    verify_adapter_evidence(rom, profile, 'music_adapter')
    verify_adapter_evidence(rom, profile, 'display_adapter')
    verify_adapter_evidence(rom, profile, 'bot_adapter')
    return rom, profile


def write_report(rom, profile, metadata, coverage, output):
    from common import write_json
    write_json(output / 'fov-hooks.json', verify_fov(rom, profile, metadata, coverage))
    write_json(output / 'input-hooks.json', verify_input_evidence(rom, profile, metadata, coverage))
    verify_adapter_evidence(rom, profile, 'music_adapter', metadata, coverage)
    verify_adapter_evidence(rom, profile, 'display_adapter', metadata, coverage)
    verify_adapter_evidence(rom, profile, 'bot_adapter', metadata, coverage)


def write_config(profile: dict, metadata: dict, output: Path, startup: bool) -> None:
    game, boot = profile['game'], profile['bootstrap']
    constants = {'ENTRY': metadata['entry_vram'], 'ROM_SIZE': game['rom_size'], 'RAM_SIZE': game['ram_size']}
    constants.update({name.upper(): value for name, value in boot.items() if type(value) is int})
    constants.update(STARTUP=int(startup))
    lines = ['/* Generated from the pinned Duke Nukem 64 ROM profile. */']
    lines.extend(f'#define BOOT_{name} UINT32_C(0x{value:x})' for name, value in constants.items())
    lines.append('static const uint8_t boot_sha1[20] = {' + ','.join(f'0x{b:02x}' for b in bytes.fromhex(game['rom_sha1'])) + '};')
    lines.append('static const uint32_t boot_parameters[][2] = {')
    lines.extend(f'    {{UINT32_C({address}), UINT32_C(0x{value:x})}},' for address, value in boot['parameters'].items())
    lines.extend(['};', ''])
    (output / 'game_config.h').write_text('\n'.join(lines))
    lines = ['/* Verified Duke FOV operands; generated from profile.toml. */']
    lines.extend(f'#define DUKE_FOV_{b["name"].upper()} UINT32_C(0x{b["value"]:x})'
                 for b in profile['fov_adapter']['bindings'])
    (output / 'duke_fov_config.h').write_text('\n'.join(lines) + '\n')
    lines = ['/* Verified Duke input operands; generated from profile.toml. */']
    lines.extend(f'#define DUKE_INPUT_{b["name"].upper()} UINT32_C(0x{b["value"]:x})'
                 for b in profile['input_adapter']['bindings'])
    (output / 'duke_input_config.h').write_text('\n'.join(lines) + '\n')
    lines = ['/* Verified Duke music operands; generated from profile.toml. */']
    lines.extend(f'#define DUKE_MUSIC_{b["name"].upper()} UINT32_C(0x{b["value"]:x})'
                 for b in profile['music_adapter']['bindings'])
    (output / 'duke_music_config.h').write_text('\n'.join(lines) + '\n')
    lines = ['/* Verified Duke display operands; generated from profile.toml. */']
    lines.extend(f'#define DUKE_DISPLAY_{b["name"].upper()} UINT32_C(0x{b["value"]:x})'
                 for b in profile['display_adapter']['bindings'])
    game_text = next(f for f in profile['display_adapter']['functions'] if f['name'] == 'game_text')
    lines.append(f'#define DUKE_DISPLAY_GAME_TEXT UINT32_C(0x{game_text["vram"]:x})')
    weapon = next(d for d in profile['display_adapter']['data'] if d['name'] == 'weapon_drawers')
    lines.extend([f'#define DUKE_DISPLAY_WEAPON_START UINT32_C(0x{weapon["vram"]:x})',
                  f'#define DUKE_DISPLAY_WEAPON_END UINT32_C(0x{weapon["vram"] + weapon["size"]:x})'])
    (output / 'duke_display_config.h').write_text('\n'.join(lines) + '\n')

    bot = profile['bot_adapter']
    lines = ['/* Verified DukeBot commands and world state. */']
    moves = {g['name']: g for g in profile['translation_operands'] if g['kind'] == 'address'}
    for b in bot['bindings']:
        value = moves[b['name']]['new'] if b['name'] in moves else b['value']
        lines.append(f'#define DUKE_BOT_{b["name"].upper()} UINT32_C(0x{value:x})')
    quotes = moves['kill_quotes']
    lines.append(f'#define DUKE_BOT_ROM_QUOTES UINT32_C(0x{quotes["old"]:x})')
    lines.append(f'#define DUKE_BOT_QUOTES UINT32_C(0x{quotes["new"]:x})')
    slots = next(g['new'] for g in profile['translation_operands'] if g['name'] == 'clear_players')
    lines.append(f'#define DUKE_BOT_MAX_PLAYERS {slots}')
    lines.extend(f'#define DUKE_BOT_{f["name"].upper()} UINT32_C(0x{f["vram"]:x})'
                 for f in bot['functions'] if f['name'] in ('cansee', 'clipmove'))
    (output / 'duke_bot_config.h').write_text('\n'.join(lines) + '\n')
