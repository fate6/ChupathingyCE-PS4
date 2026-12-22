#!/usr/bin/env python3
"""Makes the PS4's controller button glyphs, from DKrumpp's HD buttons
(port/assets/buttons_hd) and the high-res HUD's existing message sheets
(port/assets/hud, tools/hud_assets.py).

The PS4 build uses the game's own HUD and menu bitmap pipeline (not the
desktop overlay's, HALO_HD_BUTTONS), so its button pictures come from map
bitmaps. This writes:

- port/assets/hud/ps4_buttons/*.png and layout.json: PS4-only replacements
  for the maps' HUD and menu button bitmaps, embedded by tools/embed_assets.py
  under HALO_PS4 and swapped in by hud_hires.c:
    * hud_msg_icons__0.png / hud_msg_icons_sm__0.png: the HUD's and menus'
      A, B, X and Y (white masks, tinted by the game's HUD colours), with
      PlayStation Cross, Circle, Square and Triangle shapes;
    * a_butn, b_butn, x_butn, y_butn and a_butn_sm, b_butn_sm: ui.map's
      menu button pictures, in DKrumpp's gem look.
- port/assets/menus/chupathingy/prompts/ps4/*.png: the Chupathingy menus'
  PS4 prompts (prompts.xml's platform="ps4" frames).

Run it after changing tools/hud_assets.py's HUD sheets or DKrumpp's buttons;
the outputs are committed.
"""

from pathlib import Path

from PIL import Image, ImageDraw

ROOT = Path(__file__).resolve().parent.parent
BUTTONS = ROOT / "port/assets/buttons_hd"
HUD = ROOT / "port/assets/hud"
OUT = HUD / "ps4_buttons"
MENU_OUT = ROOT / "port/assets/menus/chupathingy/prompts/ps4"

# The PlayStation button for an Xbox one: A/CROSS, B/CIRCLE, X/SQUARE, Y/TRIANGLE
FACE = ("cross", "circle", "square", "triangle")
# The cells of the HUD's two message sheets that hold A, B, X and Y (the
# map sprites' rectangles at the sheets' 4x scale, layout.json's xbox
# rectangles). The sheets are the white HUD glyphs' art: keeping its alpha
# and making the RGB white lets the game tint the oval with its own colour.
HUD_CELLS = {
    "hud_msg_icons__0.png": {
        "cross": (48 * 4, 72 * 4, 72 * 4, 101 * 4),   # A
        "circle": (0, 72 * 4, 24 * 4, 102 * 4),       # B
        "square": (100 * 4, 40 * 4, 124 * 4, 70 * 4), # X
        "triangle": (24 * 4, 72 * 4, 48 * 4, 101 * 4), # Y
    },
    "hud_msg_icons_sm__0.png": {
        "cross": (68 * 4, 21 * 4, 84 * 4, 41 * 4),    # A
        "circle": (103 * 4, 0, 119 * 4, 20 * 4),      # B
        "square": (71 * 4, 0, 87 * 4, 20 * 4),        # X
        "triangle": (87 * 4, 0, 103 * 4, 20 * 4),     # Y
    },
}
# ui.map's bitmap groups, their first bitmap's CRC-32 (as hud_hires.c checks)
# and whether the PNG is a 4x gem button (128x128 for a 32x32 bitmap)
MENU_BITMAPS = (
    ("a_butn", "ui\\shell\\bitmaps\\a_butn", 1140253829),
    ("b_butn", "ui\\shell\\bitmaps\\b_butn", 2900806204),
    ("x_butn", "ui\\shell\\bitmaps\\x_butn", 2247463469),
    ("y_butn", "ui\\shell\\bitmaps\\y_butn", 783963872),
    ("a_butn_sm", "ui\\shell\\bitmaps\\a_butn_sm", 2356213272),
    ("b_butn_sm", "ui\\shell\\bitmaps\\b_butn_sm", 3999851658),
)
FACE_OF_MENU = {"a_butn": "cross", "b_butn": "circle", "x_butn": "square", "y_butn": "triangle",
                "a_butn_sm": "cross", "b_butn_sm": "circle"}
# ui.map's prompt widgets draw the top-left box of each 32x32 button bitmap
# (its other pixels were transparent in the Xbox's art). The PS4 texture
# must keep the gem inside that box or the widget crops it.
MENU_BOXES = {
    "a_butn": (26, 21), "b_butn": (26, 21),
    "x_butn": (25, 20), "y_butn": (25, 20),
    "a_butn_sm": (20, 16), "b_butn_sm": (20, 16),
}
HUD_CRC = {"hud_msg_icons__0.png": 1457896459, "hud_msg_icons_sm__0.png": 2908635490}


def white_flat(face: str, size: tuple) -> Image.Image:
    """DKrumpp's flat PlayStation button, as white RGB with its alpha mask,
    cropped to the oval and resized to size."""
    im = Image.open(BUTTONS / f"ps-{face}-flat.png").convert("RGBA")
    alpha = im.getchannel("A")
    alpha = alpha.crop(alpha.getbbox()).resize(size, Image.Resampling.LANCZOS)
    out = Image.new("RGBA", size, (255, 255, 255, 0))
    out.putalpha(alpha)
    return out


def make_hud_sheet(name: str) -> None:
    sheet = Image.open(HUD / name).convert("RGBA").copy()
    draw = ImageDraw.Draw(sheet)
    for face, rect in HUD_CELLS[name].items():
        old = sheet.crop(rect).getchannel("A").getbbox()
        if old is None:
            raise SystemExit(f"{name}: {face} cell {rect} is empty")
        inner = (rect[0] + old[0], rect[1] + old[1], rect[0] + old[2], rect[1] + old[3])
        draw.rectangle((rect[0], rect[1], rect[2] - 1, rect[3] - 1), fill=(0, 0, 0, 0))
        glyph = white_flat(face, (inner[2] - inner[0], inner[3] - inner[1]))
        sheet.alpha_composite(glyph, (inner[0], inner[1]))
    sheet.save(OUT / name)


def save_menu_gem(face: str, name: str, box: tuple) -> None:
    """DKrumpp's gem button as ui.map's 32x32 prompt bitmap (4x scale),
    fitted into the top-left box its widget draws, with the rest transparent."""
    im = Image.open(BUTTONS / f"ps-{face}-gem.png").convert("RGBA")
    width, height = 32 * 4, 32 * 4
    box_width, box_height = box[0] * 4, box[1] * 4
    side = min(box_width, box_height)
    scaled = im.resize((side, side), Image.Resampling.LANCZOS)
    out = Image.new("RGBA", (width, height), (0, 0, 0, 0))
    out.alpha_composite(scaled, ((box_width - side) // 2, (box_height - side) // 2))
    out.save(name)


def save_prompt_gem(face: str, name: str) -> None:
    """DKrumpp's gem button fitted to the prompt widget's 20x22 box (4x
    its size in the PNG): the square art scaled to the box's height and
    centred, so the widget draws the whole oval (the 28x28 prompt frame
    used to be cropped to the widget's right and bottom edges)."""
    im = Image.open(BUTTONS / f"ps-{face}-gem.png").convert("RGBA")
    width, height = 20 * 4, 22 * 4
    scaled = im.resize((height, height), Image.Resampling.LANCZOS)
    left = (scaled.width - width) // 2
    out = Image.new("RGBA", (width, height), (0, 0, 0, 0))
    out.alpha_composite(scaled.crop((left, 0, left + width, height)))
    out.save(name)


def main() -> None:
    OUT.mkdir(parents=True, exist_ok=True)
    MENU_OUT.mkdir(parents=True, exist_ok=True)
    for name in HUD_CELLS:
        make_hud_sheet(name)
    for name, _, _ in MENU_BITMAPS:
        save_menu_gem(FACE_OF_MENU[name], OUT / f"{name}.png", MENU_BOXES[name])
    # The Chupathingy menus' own prompt frames: the prompts are 20x22 in
    # the 640x480 layout, 4x that size in the PNG (as the other menu art is).
    for face, name in (("cross", "a_butn"), ("circle", "b_butn"), ("square", "x_butn"), ("triangle", "y_butn")):
        save_prompt_gem(face, MENU_OUT / f"{name}.png")

    entries = []
    for name, crc in HUD_CRC.items():
        entries.append({
            "name": name[:-4], "tag": ("ui\\hud\\bitmaps\\combined\\hud_msg_icons"
                                       if name == "hud_msg_icons__0.png"
                                       else "ui\\hud\\bitmaps\\hud_msg_icons_sm"),
            "bitmap": 0, "width": 128, "height": 128, "scale": 4, "crc": crc, "ps4": True,
        })
    for name, tag, crc in MENU_BITMAPS:
        entries.append({
            "name": name, "tag": tag, "bitmap": 0, "width": 32, "height": 32, "scale": 4, "crc": crc,
            "ps4": True,
        })
    import json
    (OUT / "layout.json").write_text(json.dumps({"assets": entries}, indent=1) + "\n")


if __name__ == "__main__":
    main()
