"""Game-specific inputs for CMake source generation."""
from pathlib import Path
from common import RecompError
from fov_analysis import verify_fov
from input_evidence import verify_adapter_evidence, verify_input_evidence


def _operand_group(name, kind, old, new, *sites):
    return dict(name=name, section='.main', kind=kind, old=old, new=new, sites=list(sites))


# Preserve the original player and input addresses. Their larger arrays occupy the
# former interpolation buffers and spawn points. Move those buffers and the
# per-slot score and AI tables above the retail cache end (0x803da800).
# Each frag row has 16 halfwords so the ROM can keep indexing with a shift.
DUKEMATCH_OPERANDS = [
    _operand_group('oldipos', 'address', 0x802a65a0, 0x807f0000,
                   (0x8007535c, 0x25ce65a0), (0x80075418, 0xac3965a0),
                   (0x8007546c, 0x24a565a0), (0x80075520, 0x271865a0)),
    _operand_group('bakipos', 'address', 0x802a75a0, 0x807f1000,
                   (0x80075464, 0x254a75a0), (0x80075528, 0x25ce75a0),
                   (0x80075530, 0x269475a0), (0x800755e4, 0x25ef75a0),
                   (0x800755ec, 0x244275a0), (0x800ac758, 0x246375a0)),
    _operand_group('spawn_points', 'address', 0x802a5630, 0x807f2000,
                   (0x8007e1e0, 0x25ef5630), (0x8007ebc4, 0x256b5630),
                   (0x800ac0dc, 0x27395630), (0x800ac888, 0x258c5630)),
    _operand_group('frags', 'address', 0x802a95a0, 0x807f2200,
                   (0x8004f200, 0x273995a0), (0x8004f4bc, 0x267395a0),
                   (0x800a3f94, 0x25ce95a0), (0x800ac2cc, 0x273995a0)),
    _operand_group('round_wins', 'address', 0x801c94d8, 0x807f2400,
                   (0x8004f704, 0x265294d8), (0x8004f71c, 0x265294d8),
                   (0x800abe98, 0x24a594d8)),
    _operand_group('kill_quotes', 'address', 0x800fed50, 0x807f2800,
                   (0x800a3fb8, 0x8c84ed50), (0x800a3ff8, 0x8c84ed50)),
    _operand_group('goal_x', 'address', 0x80279770, 0x807f2500,
                   (0x800b6500, 0x25ce9770), (0x800b6a20, 0x25ad9770),
                   (0x800b6d34, 0x25ce9770), (0x800b74a4, 0x8c429770)),
    _operand_group('goal_y', 'address', 0x80279780, 0x807f2540,
                   (0x800b6518, 0x25ad9780), (0x800b6a2c, 0x25ce9780),
                   (0x800b6d4c, 0x25ef9780), (0x800b74bc, 0x8c639780)),
    _operand_group('goal_z', 'address', 0x80279790, 0x807f2580,
                   (0x800b651c, 0x25ce9790), (0x800b6a30, 0x27189790),
                   (0x800b6ed4, 0xac2e9790)),
    _operand_group('goal_sector', 'address', 0x802797a0, 0x807f25c0,
                   (0x800b6238, 0x25ad97a0)),
    _operand_group('goal_wall', 'address', 0x802797b0, 0x807f2600,
                   (0x800b627c, 0x273997b0)),
    _operand_group('goal_sprite', 'address', 0x802797c0, 0x807f2640,
                   (0x800b6d38, 0x271897c0), (0x800b706c, 0x25ad97c0)),
    _operand_group('goals', 'address', 0x802797d0, 0x807f2680,
                   (0x800b5804, 0x271897d0)),
    _operand_group('blocked', 'address', 0x802797e0, 0x807f26c0,
                   (0x800b7184, 0x25ce97e0), (0x800b7478, 0xac2097e0)),
    _operand_group('frag_row', 'shift', 3, 5,
                   (0x8004f208, 0x0014c0c0), (0x8004f4e0, 0x001458c0),
                   (0x800a3f8c, 0x000ec8c0), (0x800ac2bc, 0x0002c0c0)),
    _operand_group('clear_players', 'limit', 4, 9,
                   (0x800ac300, 0x28810004), (0x800ac310, 0x28410004)),
    # resetpspritevars starts at 9. Repeat the four retail player palettes (9–12)
    # before reaching palette 14, which the world shader uses for green lighting.
    _operand_group('player_palette_wrap', 'limit', 17, 13,
                   (0x800ac1cc, 0x29810011)),
]


def customize_instructions(metadata, decoded, replaced):
    """Apply the expanded DukeMatch layout to the checked instruction stream."""
    section_names = {s['id']: s['name'] for s in metadata['sections']}
    relocated = {pc for f in metadata['functions'] for pc in f.get('relocation_pcs', [])}
    wanted = {(group['section'], pc) for group in DUKEMATCH_OPERANDS for pc, _ in group['sites']}
    by_pc = {}
    for key, instructions in decoded.items():
        for ins in instructions:
            site = (section_names[key[0]], ins.pc)
            if site in wanted:
                by_pc.setdefault(site, []).append((key, ins))
    seen = set()
    for group in DUKEMATCH_OPERANDS:
        for pc, word in group['sites']:
            site = (group['section'], pc)
            matches = by_pc.get(site, [])
            if len(matches) != 1 or site in seen:
                raise RecompError(f'missing, duplicate or ambiguous layout operand at {pc:#x}')
            seen.add(site)
            key, ins = matches[0]
            if key in replaced or pc in relocated or ins.word != word:
                raise RecompError(f'layout operand does not match the translated ROM at {pc:#x}')
            old, new = group['old'], group['new']
            if group['kind'] == 'address' and ins.opcode in ('addiu', 'lw', 'sw', 'lh', 'sh', 'lb', 'sb', 'lbu', 'lhu'):
                if (word & 0xffff) != (old & 0xffff):
                    raise RecompError(f'layout address mismatch at {pc:#x}')
                ins.immediate += new - old
            elif group['kind'] == 'shift' and ins.opcode == 'sll' and ins.shift == old and 0 <= new < 32:
                ins.shift = new
            elif group['kind'] == 'limit' and ins.opcode == 'slti' and ins.immediate == old and 0 < new < 32768:
                ins.immediate = new
            else:
                raise RecompError(f'invalid layout operand at {pc:#x}')
            ins.assembly += f' (native layout {group["name"]})'
    return {'translation_operands': DUKEMATCH_OPERANDS}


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
    moves = {g['name']: g for g in DUKEMATCH_OPERANDS if g['kind'] == 'address'}
    for b in bot['bindings']:
        value = moves[b['name']]['new'] if b['name'] in moves else b['value']
        lines.append(f'#define DUKE_BOT_{b["name"].upper()} UINT32_C(0x{value:x})')
    quotes = moves['kill_quotes']
    lines.append(f'#define DUKE_BOT_ROM_QUOTES UINT32_C(0x{quotes["old"]:x})')
    lines.append(f'#define DUKE_BOT_QUOTES UINT32_C(0x{quotes["new"]:x})')
    slots = next(g['new'] for g in DUKEMATCH_OPERANDS if g['name'] == 'clear_players')
    lines.append(f'#define DUKE_BOT_MAX_PLAYERS {slots}')
    lines.extend(f'#define DUKE_BOT_{f["name"].upper()} UINT32_C(0x{f["vram"]:x})'
                 for f in bot['functions'] if f['name'] in ('cansee', 'clipmove'))
    (output / 'duke_bot_config.h').write_text('\n'.join(lines) + '\n')
