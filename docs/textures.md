# Desktop texture packs

## RT64 texture packs

Pass a Rice/GLideN64 PNG archive with the same `--texture-pack` option used by GLES3:

```sh
./build/sm64-us-release/bin/sm64-us --rdp rt64.so --texture-pack "/path/to/SM64 HD.zip"
```

Use `rt64.dll` on Windows. RT64 matches the ROM's internal title and the textures
used by each draw, then streams matching PNGs directly from the ZIP. It saves
discovered mappings beside the archive as `<pack>.zip.rt64.json` for the next
launch. Debug builds print the ZIP entry and image dimensions as each replacement
loads. You can also select the archive with `RECOMP_TEXTURE_PACK`.

<a id="gles2-texture-packs-and-editor"></a>

## GLES3 texture packs and editor

HQ2x doubles the width and height of decoded N64 tiles before GLES uploads them.
It runs once per texture cache miss and blends RGBA edges, including across
repeating texture seams. Larger-than-TMEM tiles (over 8192 texels) use native
resolution. Texture packs and editor overrides use the resolution of the supplied
image. Set `RECOMP_GLES2_HQ2X=0` before launch to disable enhancement.

The native tile cache keeps up to 1,024 uploaded textures within a 64 MiB
budget, including mipmaps. Drawing a resident tile reuses its filtered image.
The lookup checks the tile contents, format, dimensions, palette state and
HQ2x edge wrapping. F5 clears the cache when switching texture modes.

For indexed tiles, the editor and replacement loader identify the tile by its
texel indices and the palette colors those indices use. A palette animation
gets a new ID when a color used by the tile changes.

The loader recognizes older AI and dropped-PNG filenames when it encounters
their original tile and palette state. Opening the editor, reloading the pack or exiting the game saves
new mappings and imports existing loose `.tile-id` files into the active ZIP
under `v64recomp/ids/`. If writing the ZIP fails, it saves the mappings in the
local overrides directory. To transfer AI edits to a Steam Deck, copy the ZIP
into the game's `texture-overrides/` directory and use a build with embedded
mapping support. Dropped PNGs are still loose files.

If several old AI edits belong to one tile, the last
one in ZIP order wins. A new AI edit saved under the stable ID takes priority.
Removing the active edit reveals the next available replacement.

Desktop GLES3 loads Rice/GLideN64 PNG ZIPs directly. On the first draw of a
texture, it checks the original texture and palette loads against the Rice
filenames in the ZIP. It remembers matches in memory. Exact IDs, CI palette or texture `$` wildcards,
and split `_rgb` / `_a` images are supported. Palette matching checks both
the GLideN64 texture-filter palette and the palette bytes transferred by the RDP.
An AI edit in the ZIP takes priority over a dropped PNG, followed by the original pack entry.
GLES decodes and uploads a matched PNG before drawing the tile. A first use
or a reload after cache eviction can take extra frame time.
Tiles matched to the same pack image share one upload. Uploaded replacements
use a separate cache that grows on demand up to 256 MiB,
including mipmaps. F5 clears the cache.
Tiles with incomplete source loads or incompatible images keep their original
appearance.

```sh
./build/banjo-kazooie-us-release/bin/banjo-kazooie-us
# Or supply a compatible pack at launch:
./build/banjo-kazooie-us-release/bin/banjo-kazooie-us --texture-pack /path/to/pack.zip
```

Press **F8** to pause and open the texture gallery. The most recently drawn
tiles appear first. The gallery keeps every tile used in the last two textured
frames, including cached replacements, plus older tiles up to a history of 128
when space remains. Thumbnails show the stored image orientation. A game can
flip or rotate that image when placing it on a wall.

In the paused game window, cyan lines mark the visible triangles. Move the
pointer over a triangle to turn its outline gold. Click anywhere inside it to
select its texture and jump to the matching gallery page. For a triangle that
uses two distinct textures, **Shift-click** adds the second to your selection.
On a single-texture triangle, it adds that texture and shows a message.
Untextured triangles can be highlighted. CPU-drawn images have no triangles to
pick. Press **Esc** or **F8** in either window to resume.

The editor is available by default on desktop in Debug and Release, without a ZIP.
Set `RECOMP_GLES2_TEXTURE_EDITOR=0` to skip observing thumbnails. Passing
`--texture-editor` or `--texture-pack ZIP` explicitly overrides this setting.
Click a thumbnail to select it by itself. **Shift-click** another thumbnail to
add it, or Shift-click a selected one to deselect it. Use the mouse wheel, **Page Up**, or **Page Down** to
browse pages while keeping the selection. Click **Improve with AI** for one tile or
**Improve each** to send each selected native tile to signed-in Codex separately. The prompt asks Codex
to preserve its pattern, motif placement, repeat spacing, palette, lettering,
tiling edges and transparency.
It asks for clean contours and gradients with pixelation artifacts removed.
The editor installs a PNG exactly **8× the native width and height**. A 32×16 tile
becomes 256×128, including when you improve it again.

For adjoining sign panels, animation frames, or other related artwork, click
the first tile, then **Shift-click** the others in sequence. Numbers on the
thumbnails show the order. Choose **Improve as set** with 2–8 tiles selected.
**Set layout** tells the AI how the selection fits together. Click it to cycle
through **Auto**, **Across**, **Down** and **Frames**. Select adjoining pieces
left to right for Across or top to bottom for Down. Select animation frames in
playback order for Frames. Auto stacks matching wide strips vertically, places
matching tall strips side by side and otherwise uses a compact grid.

The AI receives an enlarged reference with the original proportions and exact
tile bounds. For a set, the reference canvas fits the assembled tiles. The
editor maps the cuts to the returned PNG and can also recognize a sheet centered
in a larger canvas. It checks each tile at native scale for displaced features and changes
in transparency. It also checks explicit joins for new seams and checks textured
regions for a simple enlargement. If a check fails, the editor sends the model
one correction describing the problem. A second failure leaves the pack intact.
Accepted tiles keep the generated color and detail at 8×. Along silhouettes
and cutouts, the editor keeps the redraw’s high-resolution transparency so
curves and diagonals can be smooth. Uniform regions keep their original
opacity. A set is saved together.

Some games repeat a scanline in neighboring sprite strips for texture
filtering. When every join shares a matching, patterned row or column, the
editor assembles the strips into one sprite for the redraw. It can use a
solid key color behind a cutout to recover transparency from an RGB result.
It checks the assembled silhouette and splits the accepted image so both
copies of each shared edge contain identical pixels.

For N64 intensity textures (I4 and I8), the editor sends an opaque grayscale
reference. After checking the redraw, it writes the resulting intensity into
both color and alpha so the game can tint and blend it as it did the original.

Single and grouped rebuilds use the proxy’s authenticated `/v1/images/create`
route. The editor resolves it from the usual `/v1/textures/improve` URL or
accepts the image route directly.

Run `chatgpt_proxy` with `codex` on its `PATH` and signed in to ChatGPT as
the account running the server. A proxy listening on loopback publishes its
endpoint and existing bearer key for games running under the same user.
The editor discovers and checks that proxy automatically, including on a
custom port.

For a remote proxy, set `RECOMP_TEXTURE_PROXY_URL` to the full HTTPS endpoint
and use either `RECOMP_TEXTURE_PROXY_KEY` or a private one-line
`RECOMP_TEXTURE_PROXY_KEY_FILE`. The game must trust the proxy's TLS
certificate; use `RECOMP_TEXTURE_PROXY_CA_FILE` for a private CA rather than
disabling TLS verification. Alternatively, set the per-user
`$XDG_CONFIG_HOME/v64recomp/texture-proxy` (default
`~/.config/v64recomp/texture-proxy`) with the HTTPS endpoint, private bearer key,
and certificate path on three separate lines, ending with a newline. On Unix
the file must be owned by your user and private (0600). Never commit it.
Without explicit settings the editor can discover a local proxy; the game does
not start Codex directly.

A proxy quota, rate, or busy response pauses the queue and preserves the
current replacement. Resume manually after the issue clears.

You can add more tiles while Codex works. The queue
processes one job at a time. A set counts as one job, including any corrective generation. Individual edits
skip tiles already queued. A set requires every selected tile to be available.
Close the editor to resume playing while the queue runs. The game shows the pending count and estimated local finish time in the
top-right corner. A paused queue shows its pending count and pause status.
Reopen the editor to add more tiles. Each successful edit is saved to the ZIP
and the game reloads it automatically.
With `--texture-pack`, the edit goes into that ZIP. Without a supplied pack,
the editor creates `<data>/texture-overrides/textures.zip`. Each tile has its
own `v64recomp/ai/<hash>.gles.png` entry. **Remove AI version** deletes that
entry and restores the underlying dropped PNG, pack texture, or native tile.

Select one thumbnail and drop a PNG into the editor. The full image stretches
to fill the native tile in both the gallery and the game. The editor keeps the
PNG at its supplied resolution and saves it in
`<data>/texture-overrides/<hash>.gles.png`. Use **Remove replacement** to
delete a dropped PNG. If a tile has an AI version, remove it before dropping a new PNG onto that tile.
Replacement PNGs must fit the GPU limit (up to 2048 px per side) and be at most
16 MiB on disk. Rice pack images must match the native aspect ratio.
**F5** refreshes the matches and switches between original and replacement textures.

The loader and editor are built into every desktop GLES build.
WebAssembly builds omit both.
