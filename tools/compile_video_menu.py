"""Build a private CubeWnd override using the game's original menu classes.

XCR 0x203 stores little-endian node records/hashes and separate LE/BE value
pools. Child lists are shared by their word offset in the chunk allocation.
Keep the shipped pools and shared lists intact when adding PC controls.
"""
import argparse
from dataclasses import dataclass
import hashlib
from pathlib import Path
import re
import struct
import zlib
from compile_native_menu_text import DEFAULT_CATALOG, load_catalog, write_if_changed


@dataclass
class Node:
    chunk: int
    flags: int
    descriptor: int = 0
    hashes: bytes = b""
    children: list | None = None


class Registry:
    def __init__(self, data, endian):
        self.endian = endian
        offset = 0

        def word():
            nonlocal offset
            result = struct.unpack_from("<I", data, offset)[0]
            offset += 4
            return result

        def hashes(count):
            nonlocal offset
            size = ((count + 1) & ~1) * 2
            result = data[offset:offset + size]
            offset += size
            return result

        self.headers = [[word(), word(), word()] for _ in range(word())]
        count = word()
        self.root_hashes = hashes(count)
        shared = {}

        def node():
            result = Node(word(), word(), children=[])
            if result.flags & 1:
                result.descriptor = word()
                key = result.chunk, result.descriptor >> 16
                count = (result.descriptor & 0xffff) >> 1
                # The wide child stride gives leaves a zero descriptor.
                # This is not a reference to the array at chunk offset 0.
                if not count:
                    return result
                if key not in shared:
                    hs, children = hashes(count), []
                    shared[key] = hs, children
                    children.extend(node() for _ in range(count))
                result.hashes, result.children = shared[key]
            return result

        self.roots = [node() for _ in range(count)]
        self.pools = []
        for _ in self.headers:
            size = word()
            self.pools.append(bytearray(data[offset:offset + size]))
            offset += size
        assert offset == len(data)
        self.names = {}
        visited = set()

        def names(n):
            self.names[self.decode(n)[0]] = n.flags & 0xfffe
            if id(n.children) not in visited:
                visited.add(id(n.children))
                for child in n.children:
                    names(child)
        for root in self.roots:
            names(root)

    def decode(self, n):
        pool = self.pools[n.chunk]
        half = lambda p: struct.unpack_from(self.endian + "H", pool, p)[0]
        string = lambda p: bytes(pool[p:pool.index(0, p)]).decode("latin1")
        name = string((n.flags & 0xfffe) * 2 + 2)
        value = (n.flags >> 16) * 2
        kind = (half(value) >> 1) & 15
        if kind == 1:
            value = string(half(half(value + 2) * 2) * 4 + 2)
        elif kind == 0:
            value = ""
        else:
            value = (kind, bytes(pool[half(value + 2) * 2:half(value + 2) * 2 + 4]))
        return name, value

    def make(self, name, value, children=()):
        pool = self.pools[0]
        # CStr_static: tagged byte string, a 16-bit string handle, then the
        # registry's type/dimension header and pointer to that handle.
        pool.extend(b"\0" * (-len(pool) % 4))
        raw = len(pool)
        pool.extend(struct.pack(self.endian + "H", 2) + value.encode("latin1") + b"\0")
        pool.extend(b"\0" * (-len(pool) % 2))
        handle = len(pool)
        pool.extend(struct.pack(self.endian + "HHH", raw // 4, 2, handle // 2))
        assert len(pool) < 0x20000
        flags = self.names[name] | ((handle + 2) // 2 << 16)
        n = Node(0, flags, children=list(children))
        if children:
            self.set_children(n, children)
        return n

    def set_children(self, node, children):
        node.children = list(children)
        # The hash table is parallel to the child array. Preserve authored
        # order; Cube text registration depends on TEXT preceding RGN.
        def hash_name(name):
            h = 5381
            for c in name.lower().encode("latin1"):
                h = (h * 33 + (c if c < 128 else c - 256)) & 0xffffffff
            return (h - 5381) & 0xffff
        node.hashes = b"".join(struct.pack("<H", hash_name(self.decode(c)[0])) for c in children)
        node.hashes += b"\0" * (-len(node.hashes) % 4)
        header = self.headers[node.chunk]
        a, b, c = header
        offset = a * 4 + b * 3 + c
        stride = int(any(ch.flags & 1 for ch in children))
        words = len(children) * (3 + stride) + (len(children) + 1) // 2
        if offset + words > 65536 or len(children) > 32767:
            raise ValueError("Registry child array exceeds its chunk")
        header[0 if stride else 1] += len(children)
        header[2] += (len(children) + 1) // 2
        node.flags |= 1
        node.descriptor = (offset << 16) | len(children) << 1 | stride

    def encode(self):
        word = lambda n: struct.pack("<I", n)
        data = bytearray(word(len(self.headers)))
        for header in self.headers:
            data.extend(struct.pack("<III", *header))
        data.extend(word(len(self.roots)) + self.root_hashes)
        written = set()

        def node(n):
            data.extend(word(n.chunk) + word(n.flags))
            if n.flags & 1:
                data.extend(word(n.descriptor))
                if not (n.descriptor & 0xfffe):
                    return
                key = n.chunk, n.descriptor >> 16
                if key not in written:
                    written.add(key)
                    data.extend(n.hashes)
                    for child in n.children:
                        node(child)
        for root in self.roots:
            node(root)
        for pool in self.pools:
            data.extend(word(len(pool)) + pool)
        return data


SETTINGS = ("brightness", "fov", "bloom", "vsync", "fps", "resolution", "mode", "motionblur", "antialiasing", "language", "anisotropy", "aspect", "reduce_light_flicker")
SETTING_NAMES = ("BRIGHTNESS", "FIELD OF VIEW", "BLOOM", "VERTICAL SYNC", "FRAME LIMIT", "RESOLUTION", "DISPLAY", "MOTION BLUR", "ANTIALIASING", "LANGUAGE", "TEXTURE FILTERING", "DISPLAY ASPECT", "REDUCE FLICKER")
INITIAL_VALUES = ("100%", "ORIGINAL", "ON", "OFF", "60", "720P", "BORDERLESS", "OFF", "OFF", "SYSTEM", "16X", "AUTO", "OFF")
# Match KeyboardAction's order. Compact labels fit the original small-font
# action column; binding values retain fixed widths for native hit rectangles.
KEYBOARD_ACTIONS = ("MOVE FORWARD", "MOVE BACKWARD", "MOVE LEFT", "MOVE RIGHT", "LOOK UP", "LOOK DOWN",
                    "LOOK LEFT", "LOOK RIGHT", "JUMP", "USE / CONFIRM", "RELOAD", "CROUCH", "ZOOM",
                    "FIRE RIGHT WEAPON", "FIRE LEFT WEAPON", "PREVIOUS WEAPON", "NEXT WEAPON",
                    "PREV DARKNESS", "NEXT DARKNESS", "MANIFEST DARKNESS", "USE DARKNESS POWER",
                    "REDIRECT DARKLING", "JOURNAL", "PAUSE", "PREV DIALOGUE", "NEXT DIALOGUE",
                    "WALK (ALTERNATE)", "POWER RING")
KEYBOARD_PRIMARY = ("W", "S", "A", "D", "I", "K", "J", "L", "SPACE", "E", "R", "CTRL", "SHIFT",
                    "X", "Z", "1", "2", "3", "4", "Q", "G", "F", "TAB", "ENTER", "3", "4", "ALT", "V")
KEYBOARD_SECONDARY = tuple({"CROUCH": "C", "ZOOM": "MMB", "FIRE RIGHT WEAPON": "LMB",
                            "FIRE LEFT WEAPON": "RMB", "PREVIOUS WEAPON": "WHEEL DN",
                            "NEXT WEAPON": "WHEEL UP", "PREV DIALOGUE": "WHEEL UP",
                            "NEXT DIALOGUE": "WHEEL DN"}.get(action, "UNBOUND") for action in KEYBOARD_ACTIONS)


def localized_text(text, region, translations):
    """Translate generated TEXT only, retaining byte-based glyph/cell sizing."""
    if translations is None:
        return text
    token, value = text.split(", ", 1)
    if not value.strip() or value == "|":
        return text
    if value.startswith("§"):
        return text  # Original localized resources remain owned by the dump.

    def lookup(english):
        if english not in translations:
            raise ValueError(f"Missing Russian menu translation: {english}")
        return translations[english]

    if value.startswith("< ") and value.endswith(" >"):
        original = value[2:-2].strip()
        translated = original if re.fullmatch(r"\d+(?:\.\d+)?(?:%|P|X)?", original) else lookup(original)
        value = "< " + translated.center(12) + " >"
    elif value.startswith("[") and value.endswith("]"):
        original = value[1:-1].strip()
        translated = lookup(original) if original == "UNBOUND" else original
        value = "[" + translated.center(8) + "]"
    elif value.startswith("PAGE "):
        value = lookup("PAGE") + value[4:]
    else:
        value = lookup(value)
    width = int(region.split(",")[2]) * (2 if token == "sc" else 1)
    if len(value) > width:
        raise ValueError(f"Russian menu text exceeds its {width}-glyph region: {text}")
    return token + ", " + value


def replace_video_page(registry, translations=None):
    r = registry
    page, = [n for n in r.roots if r.decode(n) == ("WINDOW", "options_video")]
    # Preserve the original calibration page class, properties and navigation.
    # Its Gamma and color profile controls use the original option_update/save
    # dispatch, including the profile list and selected-value localization.
    properties = [c for c in page.children if r.decode(c)[0] != "WINDOW"]
    original_controls = [(n, dict(r.decode(c) for c in n.children))
                         for n in page.children if r.decode(n)[0] == "WINDOW"]
    gamma_label, = [n for n, p in original_controls if p.get("TEXT") == "sc, §LMENU_GAMMA"]
    gamma_controls = [n for n, p in original_controls if p.get("GROUP") == "gamma"]
    assert len(gamma_controls) == 2
    profile_label, = [n for n, p in original_controls if p.get("TEXT") == "sc, §LMENU_VIDEO_CABLEPROFILE"]
    profile_controls = [n for n, p in original_controls if p.get("GROUP") == "cableprofile"]
    assert len(profile_controls) == 2
    def relocated(original, region, *, hidden_focus=False, group=None):
        children = [r.make("RGN", region) if r.decode(c)[0] == "RGN" else
                    r.make("GROUP", group) if group is not None and r.decode(c)[0] == "GROUP" else c
                    for c in original.children]
        if hidden_focus:
            # The grouped value text paints the selection highlight. Suppress
            # the blank button's wider rectangle without shrinking its hit
            # area. Geometry loading looks up STYLE by sorted name hash, so
            # insert it before OPTION instead of appending it to the list.
            option_index = next(i for i, c in enumerate(children) if r.decode(c)[0] == "OPTION")
            children.insert(option_index, r.make("STYLE", "HIDDENFOCUS"))
        return r.make("WINDOW", r.decode(original)[1], children)
    def window(cls, text, region, script=None, identifier=None):
        children = [r.make("CLASSNAME", cls), r.make("TEXT", localized_text(text, region, translations))]
        if script:
            children.append(r.make("SCRIPT_PRESSED", script))
            children.append(r.make("ALWAYSPAINT", "1"))
        if identifier:
            children.append(r.make("ID", identifier))
            if not script:
                children.append(r.make("ALWAYSPAINT", "1"))
        # Preserve the original control's property order and native sizing.
        children.append(r.make("RGN", region))
        return r.make("WINDOW", "", children)
    # The native rows and original calibration controls fit above the
    # footer by using the top two cells for the heading on the existing grid.
    properties.append(window("CubeText", "nc, §LMENU_VIDEO_HEADING", "0,0,20,2"))
    for row, (key, name, initial) in enumerate(zip(SETTINGS, SETTING_NAMES, INITIAL_VALUES)):
        y = 2 + row + 3 * (row > 0)
        if key == "fov":
            properties.extend([
                window("CubeText", "sc, FOV: ORIGINAL", f"1,{y},10,1", identifier="DARKRECOMP_FOV_CAPTION"),
                # The retail TEXT property establishes the initial focus/hit
                # rectangle. Spaces alone produce an empty control. The native
                # paint hook hides this seed label after geometry is loaded.
                window("CubeButton", "sc, < " + "ORIGINAL".center(12) + " >", f"11,{y},8,1", "darkrecomp.fov"),
                r.make("WINDOW", "", [r.make("CLASSNAME", "CubeOptionMeter"),
                    r.make("ID", "DARKRECOMP_FOV_SLIDER"), r.make("ALWAYSPAINT", "1"),
                    r.make("RGN", f"11,{y},8,1")])])
            continue
        properties.append(window("CubeText", "sc, " + name, f"1,{y},10,1"))
        properties.append(window("CubeButton", "sc, < " + initial.center(12) + " >", f"11,{y},8,1", "darkrecomp." + key))
        if row == 0:
            properties.append(relocated(gamma_label, "1,3,10,1"))
            properties.extend(relocated(n, "11,3,8,1") for n in gamma_controls)
            # Keep the original two-row profile layout wide enough for its
            # localized label and selected value. The button and value text
            # intentionally share a region, like the Gamma button and meter.
            # A separate focus group avoids the retail cableprofile arrow
            # painter, which assumes the original calibration-page layout.
            # The original option bindings still handle selection and saving.
            properties.append(relocated(profile_label, "1,4,18,1"))
            properties.extend(relocated(n, "1,5,18,1", hidden_focus=p["CLASSNAME"] == "CubeOptionButton",
                                        group="colorprofile")
                              for n, p in original_controls if p.get("GROUP") == "cableprofile")
    properties.append(window("CubeText", "sc, RESTART FOR LANGUAGE AND SOME MODES", "0,18,20,1"))
    properties.append(window("CubeText", "sc, LEFT/RIGHT: CHANGE; CONFIRM: NEXT", "0,19,20,1"))
    r.set_children(page, properties)


def add_subtitle_size(r, translations=None):
    page, = [n for n in r.roots if r.decode(n) == ("WINDOW", "options_subtitles")]

    def window(cls, text, region, script=None, identifier=None):
        children = [r.make("CLASSNAME", cls), r.make("TEXT", localized_text(text, region, translations))]
        if script:
            children.extend((r.make("SCRIPT_PRESSED", script), r.make("ALWAYSPAINT", "1")))
        if identifier:
            children.extend((r.make("ALWAYSPAINT", "1"), r.make("ID", identifier)))
        children.append(r.make("RGN", region))
        return r.make("WINDOW", "", children)

    # Keep all authored category controls and their native option bindings.
    # The size value uses the same live CubeButton action as other PC settings.
    r.set_children(page, [*page.children,
        window("CubeText", "sc, SUBTITLE SIZE", "2,15,8,1", identifier="DARKRECOMP_SUBTITLE_SIZE"),
        window("CubeButton", "sc, < " + "100%".center(12) + " >", "11,15,8,1", "darkrecomp.subtitle_scale"),
        window("CubeText", "sc, LEFT/RIGHT: CHANGE; CONFIRM: NEXT", "0,19,20,1", identifier="DARKRECOMP_SUBTITLE_HELP"),
    ])


def add_pc_menu_actions(r, translations=None, *, power_ring=True):
    def window(cls, text, region, script=None, *, style=None, always_paint=False, identifier=None):
        children = [r.make("CLASSNAME", cls), r.make("TEXT", localized_text(text, region, translations))]
        if script:
            children.append(r.make("SCRIPT_PRESSED", script))
        if always_paint:
            children.append(r.make("ALWAYSPAINT", "1"))
        if style:
            children.append(r.make("STYLE", style))
        if identifier:
            children.append(r.make("ID", identifier))
        children.append(r.make("RGN", region))
        return r.make("WINDOW", "", children)

    # Extend the actual retail menus (MainMenu/GAMEMENU are only forks).
    for name in ("MainMenu_NoCheckpoint", "MainMenu_GotCheckpoint", "GAMEMENU_real"):
        page, = [n for n in r.roots if r.decode(n) == ("WINDOW", name)]
        buttons = [dict(r.decode(c) for c in n.children) for n in page.children
                   if r.decode(n)[0] == "WINDOW"]
        last_row = max(int(b["RGN"].split(",")[1]) for b in buttons if b.get("CLASSNAME") == "CubeButton")
        r.set_children(page, [*page.children, window("CubeButton", "nc, EXIT GAME",
            f"0,{last_row + 2},20,1", "cg_submenu('darkrecomp_exit_confirm')")])

    controls, = [n for n in r.roots if r.decode(n) == ("WINDOW", "options_controller")]
    children = list(controls.children)
    # Insert in authored navigation order between Advanced and Invert Y.
    index = next(i for i, n in enumerate(children) if r.decode(n)[0] == "WINDOW"
                 and dict(r.decode(c) for c in n.children).get("RGN") == "1, 11, 10, 1")
    children.insert(index, window("CubeButton", "nc, KEYBOARD BINDINGS", "0,9,20,1", "darkrecomp.keybindings"))
    # The retail controller settings end at row 15. Keep their option bindings
    # and keyboard navigation intact, then add an independent mouse multiplier
    # using the same native value button and sizing as the PC video settings.
    children.extend([
        window("CubeText", "sc, MOUSE SENSITIVITY", "1,17,10,1"),
        window("CubeButton", "sc, < " + "1.0X".center(12) + " >", "11,17,8,1",
               "darkrecomp.mouse_sensitivity", always_paint=True),
        window("CubeText", "sc, MOVEMENT STYLE", "1,18,7,1"),
        window("CubeButton", "sc, < " + "ORIGINAL".center(18) + " >", "9,18,11,1",
               "darkrecomp.movement_style", always_paint=True),
        window("CubeText", "sc, ALTERNATE MOVEMENT IS EXPERIMENTAL", "0,19,20,1")])
    r.set_children(controls, children)

    original_root_count = len(r.roots)
    # Keep confirmation inside the game and put Cancel first in focus order.
    r.roots.append(r.make("WINDOW", "darkrecomp_exit_confirm", [
        r.make("CLASSNAME", "CubeMenu"),
        r.make("ACCELLERATOR_1", "gui_cancel,,cg_prevmenu()"),
        r.make("ACCELLERATOR_2", "gui_back,,cg_prevmenu()"),
        # CubeMenu's original registry loader (sub_8239AE50) initializes its
        # glyph/cell lookup only when this property exists. Empty is the
        # retail spelling; omitting it leaves an entirely black menu.
        r.make("DEFAULTLOOKUP", ""), r.make("RGN", "0,0,640,480"),
        r.make("STYLE", "HIDDENFOCUS"),
        window("CubeText", "nc, EXIT GAME?", "0,5,20,2"),
        window("CubeText", "sc, UNSAVED PROGRESS WILL BE LOST.", "0,8,20,1"),
        window("CubeButton", "nc, CANCEL", "0,11,20,1", "cg_prevmenu()"),
        window("CubeButton", "nc, EXIT GAME", "0,13,20,1", "darkrecomp.exit"),
    ]))
    actions = [i for i, name in enumerate(KEYBOARD_ACTIONS) if power_ring or name != "POWER RING"]
    page_count = (len(actions) + 5) // 6
    for page in range(page_count):
        # cg_switchmenu is the retail controller-template pagination route.
        # It replaces the current page without adding a submenu history level.
        previous, following = (page - 1) % page_count + 1, (page + 1) % page_count + 1
        children = [r.make("CLASSNAME", "CubeMenu"),
            r.make("ID", f"DARKRECOMP_KEYBOARD_{page + 1}"),
            r.make("ACCELLERATOR_1", "gui_cancel,,cg_prevmenu()"),
            r.make("ACCELLERATOR_2", "gui_back,,cg_prevmenu()"),
            r.make("DEFAULTLOOKUP", ""), r.make("RGN", "0,0,640,480"),
            r.make("STYLE", "HIDDENFOCUS"),
            window("CubeText", "nc, KEYBOARD BINDINGS", "0,4,20,2"),
            window("CubeText", "sc, ACTION", "1,6,9,1"),
            window("CubeText", "sc, PRIMARY", "10,6,5,1"),
            window("CubeText", "sc, SECONDARY", "15,6,5,1")]
        for row, action in enumerate(actions[page * 6:(page + 1) * 6]):
            y = 7 + row
            children.append(window("CubeText", "sc, " + KEYBOARD_ACTIONS[action], f"1,{y},9,1"))
            # Retail TEXT sizing trims plain padding. Visible endpoints keep
            # the full five-cell hit/paint region for every live key name.
            for slot, x, width, values in ((0, 10, 5, KEYBOARD_PRIMARY), (1, 15, 5, KEYBOARD_SECONDARY)):
                children.append(window("CubeButton", "sc, [" + values[action].center(8) + "]",
                    f"{x},{y},{width},1", f"darkrecomp.keyboard.bind.{action}.{slot}", always_paint=True))
        children.extend([
            window("CubeButton", "sc, PREVIOUS", "1,14,6,1", f"cg_switchmenu('darkrecomp_keyboard_{previous}')"),
            window("CubeText", f"sc, PAGE {page + 1}/{page_count}", "7,14,6,1"),
            window("CubeButton", "sc, NEXT", "13,14,6,1", f"cg_switchmenu('darkrecomp_keyboard_{following}')"),
            window("CubeButton", "sc, DEFAULTS", "1,16,7,1", "darkrecomp.keyboard.defaults"),
            window("CubeButton", "sc, SAVE", "8,16,5,1", "darkrecomp.keyboard.save", always_paint=True),
            window("CubeButton", "sc, CANCEL", "13,16,6,1", "darkrecomp.keyboard.cancel")])
        r.roots.append(r.make("WINDOW", f"darkrecomp_keyboard_{page + 1}", children))
    # Preserve the parallel root lookup table, including descriptor roots.
    h = 5381
    for c in b"window":
        h = (h * 33 + c) & 0xffffffff
    r.root_hashes = r.root_hashes[:original_root_count * 2] + struct.pack("<H", (h - 5381) & 0xffff) * (len(r.roots) - original_root_count)
    r.root_hashes += b"\0" * (-len(r.root_hashes) % 4)


def compile_menu(source, translations=None, *, power_ring=True):
    data = bytearray(source)
    assert data[:15] == b"MOS DATAFILE2.0"
    payloads = []
    for entry, endian in ((0x30, "<"), (0x60, ">")):
        offset, size, version = struct.unpack_from("<III", data, entry + 32)
        assert version == 0x203
        r = Registry(data[offset:offset + size], endian)
        replace_video_page(r, translations)
        add_subtitle_size(r, translations)
        add_pc_menu_actions(r, translations, power_ring=power_ring)
        payloads.append(r.encode())
    output = data[:0x90]
    for entry, payload in zip((0x30, 0x60), payloads):
        struct.pack_into("<II", output, entry + 32, len(output), len(payload))
        output.extend(payload)
    return output


def registry_reads(data):
    """The guest reads the datafile header, both entries and the BE registry."""
    if len(data) < 0x90:
        raise ValueError("Truncated registry header")
    start, size = struct.unpack_from("<II", data, 0x80)
    if start < 0x90 or size == 0 or start + size > len(data):
        raise ValueError("Invalid big-endian registry extent")
    return len(data), [(0, data[:0x30]), (0, data[:0x90]), (start, data[start:start + size])]


def replace_cached_reads(source, replacements, *, level=9):
    """Refresh selected XDF 0x101 reads without changing their names or order.

    Each replacement supplies the original and new file sizes and ordered
    (file offset, bytes) pairs. The stream offset is independent of the file
    offset. Unrelated reads can move in the stream but retain their bytes.
    """
    if len(source) < 16:
        raise ValueError("Truncated startup cache")
    version, string_size = struct.unpack_from("<II", source)
    files_at = 12 + string_size
    if version != 0x101 or files_at + 4 > len(source):
        raise ValueError("Unknown startup cache format")
    strings = source[8:8 + string_size]
    file_count, = struct.unpack_from("<I", source, files_at - 4)
    blocks_at = files_at + file_count * 24 + 4
    if blocks_at > len(source):
        raise ValueError("Truncated startup file table")
    block_count, = struct.unpack_from("<I", source, blocks_at - 4)
    stream_at = blocks_at + block_count * 20
    if stream_at >= len(source):
        raise ValueError("Truncated startup read table")
    header = bytearray(source[:stream_at])
    edits = {}
    matched = set()
    for index in range(file_count):
        at = files_at + index * 24
        pos, first, last, length = struct.unpack_from("<4I", header, at)
        end = strings.find(b"\0", pos)
        if end < 0:
            raise ValueError("Invalid startup file name")
        name = strings[pos:end].lower()
        if name not in replacements:
            continue
        (expected, old), (size, new) = replacements[name]
        if (name in matched or length != expected or first > last or last >= block_count
                or len(old) != last - first + 1 or len(old) != len(new)):
            raise ValueError(f"Unexpected cached reads for {name!r}")
        matched.add(name)
        struct.pack_into("<I", header, at + 12, size)
        for seq, (original, updated) in enumerate(zip(old, new), first):
            if seq in edits or updated[0] + len(updated[1]) > size:
                raise ValueError("Overlapping or out-of-bounds cache replacement")
            edits[seq] = index, seq + 1 if seq != last else 0xffffffff, original, updated
    if matched != replacements.keys():
        raise ValueError("Missing startup cache file")

    inflate = zlib.decompressobj()
    payload = inflate.decompress(source[stream_at:]) + inflate.flush()
    if not inflate.eof or inflate.unused_data:
        raise ValueError("Invalid startup cache compression")
    rewritten = bytearray()
    old_end = 0
    for index in range(block_count):
        at = blocks_at + index * 20
        next_block, file_index, size, file_offset, stream_offset = struct.unpack_from("<5I", header, at)
        if stream_offset != old_end or size > len(payload) - old_end or file_index >= file_count:
            raise ValueError("Invalid startup cache read")
        old_end += size
        chunk = payload[stream_offset:old_end]
        if index in edits:
            owner, following, original, updated = edits[index]
            if (file_index, next_block) != (owner, following) or (file_offset, chunk) != original:
                raise ValueError("Cached read differs from the supplied source")
            file_offset, chunk = updated
        struct.pack_into("<III", header, at + 8, len(chunk), file_offset, len(rewritten))
        rewritten.extend(chunk)
    if old_end != len(payload):
        raise ValueError("Unreferenced startup cache data")
    return header + zlib.compress(rewritten, level=level)


def compile_menu_archive(source, original_menu, replacement):
    return replace_cached_reads(source, {
        b"gui\\cubewnd.xcr": (registry_reads(original_menu), registry_reads(replacement)),
    })


def menu_source_hashes(menu_source, archive_source):
    """Pin the two original assets used for the bundled menu overrides."""
    return hashlib.sha256(menu_source).hexdigest() + "\n" + hashlib.sha256(archive_source).hexdigest() + "\n"


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--archive-source", type=Path)
    parser.add_argument("--archive-output", type=Path)
    parser.add_argument("--russian-output", type=Path)
    parser.add_argument("--russian-catalog", type=Path, default=DEFAULT_CATALOG)
    parser.add_argument("--no-power-ring", action="store_true",
                        help="Omit the binding on renderers without a power ring overlay")
    args = parser.parse_args()
    assert args.source.resolve() != args.output.resolve(), "Never overwrite the shipped registry"
    source = args.source.read_bytes()
    result = compile_menu(source, power_ring=not args.no_power_ring)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    if not args.output.exists() or args.output.read_bytes() != result:
        args.output.write_bytes(result)
    if args.russian_output:
        assert args.russian_output.resolve() not in (args.source.resolve(), args.output.resolve()), "Russian menu output must be private"
        write_if_changed(args.russian_output, compile_menu(
            source, load_catalog(args.russian_catalog), power_ring=not args.no_power_ring))
    if args.archive_source or args.archive_output:
        assert args.archive_source and args.archive_output
        assert args.archive_source.resolve() != args.archive_output.resolve()
        archive_source = args.archive_source.read_bytes()
        archive = compile_menu_archive(archive_source, source, result)
        args.archive_output.parent.mkdir(parents=True, exist_ok=True)
        if not args.archive_output.exists() or args.archive_output.read_bytes() != archive:
            args.archive_output.write_bytes(archive)
        metadata_path = args.output.with_name(args.output.name + ".source.sha256")
        metadata = menu_source_hashes(source, archive_source).encode("ascii")
        if not metadata_path.exists() or metadata_path.read_bytes() != metadata:
            metadata_path.write_bytes(metadata)
