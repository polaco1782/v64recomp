"""Ahead-of-time translation of private ReaperBot and ZeusBot QuakeC programs."""
import argparse
import hashlib
import re
import struct
import zipfile
from pathlib import Path


DIGEST = 'e50bc558d5633b6c753210d358756fa1f272b99d75f62a91c978a15d7b26406e'
HELPERS = {'crandom', 'anglemod', 'FacingIdeal', 'visible', 'W_SetCurrentAmmo', 'W_CheckNoAmmo',
           'SetNewParms', 'DecodeLevelParms', 'W_BestWeapon', 'SUB_Null'}


def slot_assignment(dest, src, width):
    if dest == src:
        return ''
    if width == 1:
        return f'q[{dest}] = q[{src}];'
    if width == 3:
        return f'qc_copy_vector(q + {dest}, q + {src});'
    raise ValueError(f'Unexpected QuakeC value width {width}')


def statement(pc, op, a, b, c):
    f, g, h = (f'q[{i}].f' for i in (a, b, c))
    u, v, w = (f'q[{i}].u' for i in (a, b, c))
    arithmetic = {1: '*', 5: '/', 6: '+', 8: '-', 10: '==', 15: '!=', 20: '<=', 21: '>=',
                  22: '<', 23: '>', 62: '&&', 63: '||'}
    if op in arithmetic:
        return f'{h} = {f} {arithmetic[op]} {g};'
    if op == 2:
        terms = [f'q[{a+i}].f * q[{b+i}].f' for i in range(3)]
        return f'{h} = ' + ' + '.join(terms) + ';'
    if op in (3, 4, 7, 9):
        sign = {3: '*', 4: '*', 7: '+', 9: '-'}[op]
        return ' '.join(f'q[{c+i}].f = q[{a if op == 3 else a+i}].f {sign} q[{b if op == 4 else b+i}].f;'
                        for i in range(3))
    if op in (11, 16, 45):
        eq = ' && '.join(f'q[{a+i}].f == ' + ('0' if op == 45 else f'q[{b+i}].f') for i in range(3))
        return f'{h} = {"!" if op == 16 else ""}({eq});'
    if op in (12, 17):
        comparison = f'strcmp(qstring({u}), qstring({v}))'
        return f'{h} = {"!" if op == 12 else ""}{comparison};'
    if op in (13, 14, 18, 19):
        return f'{h} = {u} {"==" if op <= 14 else "!="} {v};'
    if op == 30:
        return f'{w} = field_address({u}, {v}, 1);'
    if 24 <= op <= 29:
        if op == 25:
            return f'qc_copy_vector(q + {c}, fields + field_address({u}, {v}, 3));'
        return f'q[{c}] = fields[field_address({u}, {v}, 1)];'
    if 31 <= op <= 36:
        return slot_assignment(b, a, 3 if op == 32 else 1)
    if 37 <= op <= 42:
        if op == 38:
            return f'qc_copy_vector(field_pointer({v}, 3), q + {a});'
        return f'*field_pointer({v}, 1) = q[{a}];'
    if op in (0, 43):
        if a == 1:  # The result of the preceding call is already in the return slots.
            return 'goto done;'
        return f'q[1] = q[{a}]; q[2] = q[{a+1}]; q[3] = q[{a+2}]; goto done;'
    if op in (44, 46, 47, 48):
        expression = {44: f, 46: f'*qstring({u})', 47: u, 48: u}[op]
        return f'{h} = !{expression};'
    if op in (49, 50):
        return f'if ({"!" if op == 50 else ""}{u}) goto L{pc+b};'
    if 51 <= op <= 59:
        return f'invoke({u});'
    if op == 60:
        return f'set_state({f}, {v});'
    if op == 61:
        return f'goto L{pc+a};'
    if op in (64, 65):
        return f'{h} = (int){f} {"&" if op == 64 else "|"} (int){g};'
    raise ValueError(f'Unknown opcode {op} at {pc}')


ZEUS_ROUTINES = {
    'ai_stand', 'ai_follow', 'ai_run', 'ai_run_and_shoot', 'SetThink', 'SetFollowGoal',
    'EntityOrigin', 'visible', 'CanHit', 'FindTarget', 'FoundTarget', 'ReactionTime',
    'ResetGoalEntity', 'WeaponRange', 'ChooseWeapon', 'attack', 'fire', 'fire_shotgun',
    'ChanceToHit', 'MissTarget', 'CheckAttack', 'PathClear', 'CheckPitch',
    'WaterLevel', 'ai_swim', 'CheckWaterJump', 'allstop',
}


def selected(bot, filename, label):
    if bot == 'reaper':
        return 'bot' in filename or label in HELPERS
    if not label.startswith('ZEUS_'):
        return False
    name = label[5:]
    frames = r'(stand|follow|run|shot_atk|axe[bcd]?|axefollow|axerun|axestand|axewater|waterstand)[0-9]+'
    return name in ZEUS_ROUTINES or re.fullmatch(frames, name) is not None


def generate(archive, output, bot='reaper'):
    size, digest = ((481376, DIGEST) if bot == 'reaper' else
                    (639992, 'e5f29527d185c49d9d2e9760c3af622be4f5fac15a9aaa31978f19ed12ebb502'))
    with zipfile.ZipFile(archive) as source:
        member = source.getinfo('PROGS.DAT')
        if member.file_size != size:
            raise ValueError(f'Unexpected {bot} PROGS.DAT size')
        data = source.read(member)
    if hashlib.sha256(data).hexdigest() != digest:
        raise ValueError(f'{bot} PROGS.DAT fingerprint mismatch')
    header = struct.unpack_from('<15i', data)

    def records(index, layout):
        offset, count = header[index:index+2]
        return list(struct.iter_unpack(layout, data[offset:offset+count*struct.calcsize(layout)]))

    strings = data[header[10]:header[10]+header[11]]
    def name(offset):
        return strings[offset:strings.index(0, offset)].decode('latin1')

    functions = records(8, '<7i8B')
    statements = records(2, '<Hhhh')
    starts = sorted({row[0] for row in functions if row[0] > 0} | {len(statements)})
    ends = dict(zip(starts, starts[1:]))
    result = []
    emit = result.append
    emit('/* Generated privately from the fingerprinted program. */')
    emit(f'enum {{ Q_WORDS = {header[13]}, Q_FIELDS = {header[14]}, Q_FUNCTIONS = {len(functions)} }};')
    symbols = {}
    for prefix, entries in [('G', records(4, '<HHi')), ('E', records(6, '<HHi'))]:
        for _, index, offset in entries:
            label = name(offset)
            if re.fullmatch(r'[A-Za-z_]\w*', label):
                symbols.setdefault(f'{prefix}_{label}', index)
    for i, row in enumerate(functions[1:], 1):
        symbols['FN_' + name(row[4])] = i
    for label, value in symbols.items():
        emit(f'#define {label} {value}')
    for label, values, ctype in [('initial', [x[0] for x in records(12, '<I')], 'uint32_t'),
                                  ('pool', strings, 'unsigned char')]:
        emit(f'static const {ctype} {label}[] = {{')
        for i in range(0, len(values), 16):
            emit(','.join(map(str, values[i:i+16])) + ',')
        emit('};')
    emit('static Word q[Q_WORDS], fields[ENTITY_LIMIT * Q_FIELDS];')
    compiled = []
    for i, (start, local, count, _, label, filename, argc, *widths) in enumerate(functions):
        label = name(label)
        if start <= 0 or not selected(bot, name(filename), label):
            continue
        compiled.append((i, label))
        emit(f'static void qc_{label}(void) {{')
        if count:
            emit(f'Word saved[{count}]; memcpy(saved, q + {local}, sizeof(saved));')
        pos = local
        for j, width in enumerate(widths[:argc]):
            emit(slot_assignment(pos, 4 + 3*j, width))
            pos += width
        body = list(enumerate(statements[start:ends[start]], start))
        labels = {pc+(a if op == 61 else b) for pc,(op,a,b,c) in body if op in (49, 50, 61)}
        for pc, (op,a,b,c) in body:
            if pc in labels:
                emit(f'L{pc}:')
            emit(statement(pc, op, a, b, c))
        emit('done:;')
        if count:
            emit(f'memcpy(q + {local}, saved, sizeof(saved));')
        emit('}')
    if bot == 'reaper':
        # The PC item spawn functions install the bot's weighting and route-cache callbacks.
        emit('static const struct ItemBinding { const char *name; unsigned weight, cache, update; } items[] = {')
        for start, _, _, _, label, _, *_ in functions:
            if start <= 0:
                continue
            slots = {}
            body = statements[start:ends[start]]
            for (op, _, field, _), (store, value, _, _) in zip(body, body[1:]):
                if op == 30 and store == 42:
                    slots[field] = struct.unpack_from('<I', data, header[12] + value*4)[0]
            callbacks = [slots.get(symbols['G_' + field], 0) for field in ('th_weight','th_cache','th_update')]
            if callbacks[0]:
                emit(f'{{"{name(label)}", {callbacks[0]}, {callbacks[1]}, {callbacks[2]}}},')
        emit('};')
    emit('static void (*const code[Q_FUNCTIONS])(void) = {')
    for i, label in compiled:
        emit(f'[{i}] = qc_{label},')
    emit('};')
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text('\n'.join(result) + '\n')
    print(f'Translated {len(compiled)} QuakeC functions to native C')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('archive', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--bot', choices=('reaper', 'zeus'), default='reaper')
    options = parser.parse_args()
    generate(options.archive, options.output, options.bot)
