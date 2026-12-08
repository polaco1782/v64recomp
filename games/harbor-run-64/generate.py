"""Emit the cartridge load and verification parameters for the desktop adapter."""
def write_config(profile, metadata, output, startup):
    game = profile["game"]
    constants = dict(profile["bootstrap"], entry=metadata["entry_vram"],
                     rom_size=game["rom_size"], ram_size=game["ram_size"])
    lines = [f"#define BOOT_{k.upper()} UINT32_C(0x{v:x})" for k,v in constants.items()]
    digest = ", ".join(f"0x{v:02x}" for v in bytes.fromhex(game["rom_sha1"]))
    lines.append(f"static const uint8_t boot_sha1[20] = {{{digest}}};")
    (output / "game_config.h").write_text("\n".join(lines) + "\n")
