"""Non-rendering checks for the original menu registry override."""
from pathlib import Path
import hashlib
import os
import struct
import sys
import unittest
import zlib

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from compile_video_menu import (Registry, SETTINGS, KEYBOARD_ACTIONS, KEYBOARD_PRIMARY,
                               KEYBOARD_SECONDARY, compile_menu, compile_menu_archive, menu_source_hashes)
from compile_native_menu_text import load_catalog

GAME = Path(os.environ.get("DARK_MENU_TEST_GAME_DIRECTORY", ROOT / "Darkness"))


def registries(data):
    for entry, endian in ((0x30, "<"), (0x60, ">")):
        offset, size = struct.unpack_from("<II", data, entry + 32)
        yield Registry(data[offset:offset + size], endian), bytes(data[offset:offset + size])


def tree(registry, node):
    return registry.decode(node), tuple(tree(registry, c) for c in node.children)


def archive_reads(data):
    """Decode the file/read tables independently of the menu packager."""
    string_bytes = int.from_bytes(data[4:8], "little")
    strings = data[8:8 + string_bytes]
    position = 8 + string_bytes
    count = int.from_bytes(data[position:position + 4], "little")
    position += 4
    files = [struct.unpack_from("<6I", data, position + i * 24) for i in range(count)]
    position += count * 24
    count = int.from_bytes(data[position:position + 4], "little")
    position += 4
    blocks = [struct.unpack_from("<5I", data, position + i * 20) for i in range(count)]
    payload = zlib.decompress(data[position + count * 20:])
    result = {}
    for file_index, record in enumerate(files):
        name = strings[record[0]:].split(b"\0", 1)[0].decode("ascii")
        reads = []
        block_index = record[1]
        while block_index != 0xffffffff:
            assert len(reads) <= len(blocks)
            following, owner, length, file_offset, payload_offset = blocks[block_index]
            assert owner == file_index
            chunk = payload[payload_offset:payload_offset + length]
            assert len(chunk) == length and file_offset + length <= record[3]
            reads.append((file_offset, chunk))
            if following == 0xffffffff:
                assert block_index == record[2]
            block_index = following
        result[name] = (record[3:], reads)
    return result


class VideoMenu(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source = (GAME / "Content/Gui/CubeWnd.xcr").read_bytes()
        cls.output = compile_menu(cls.source)
        cls.archive = (GAME / "Content/Xdf/GameContext_Create.XDF").read_bytes()

    def test_russian_menu_translates_generated_text_and_preserves_original_resources(self):
        translations = load_catalog()
        output = compile_menu(self.source, translations)
        for (before, _), (english, _), (russian, _) in zip(
                registries(self.source), registries(self.output), registries(output)):
            self.assertEqual(russian.root_hashes, english.root_hashes)
            self.assertEqual(len(russian.roots), len(english.roots))
            originals = {before.decode(n)[1]: n for n in before.roots}
            translated_controls = 0
            for english_root, russian_root in zip(english.roots, russian.roots):
                self.assertEqual(english.decode(english_root), russian.decode(russian_root))
                name = english.decode(english_root)[1]
                original_controls = [tree(before, n) for n in originals[name].children
                                     if before.decode(n)[0] == "WINDOW"] if name in originals else []
                self.assertEqual(len(english_root.children), len(russian_root.children))
                for english_control, russian_control in zip(english_root.children, russian_root.children):
                    original = tree(english, english_control)
                    if english.decode(english_control)[0] != "WINDOW" or original in original_controls:
                        self.assertEqual(tree(russian, russian_control), original)
                        continue
                    ep = dict(english.decode(c) for c in english_control.children)
                    rp = dict(russian.decode(c) for c in russian_control.children)
                    self.assertEqual({k: v for k, v in rp.items() if k != "TEXT"},
                                     {k: v for k, v in ep.items() if k != "TEXT"})
                    if "TEXT" not in ep:
                        continue
                    token, text = ep["TEXT"].split(", ", 1)
                    ru_token, ru_text = rp["TEXT"].split(", ", 1)
                    self.assertEqual(ru_token, token)
                    if text.startswith("§"):
                        self.assertEqual(ru_text, text)
                        continue
                    width = int(rp["RGN"].split(",")[2]) * (2 if token == "sc" else 1)
                    self.assertLessEqual(len(ru_text), width, name)
                    if not text.strip() or text == "|":
                        self.assertEqual(ru_text, text)
                    elif text.startswith("< "):
                        value = text[2:-2].strip()
                        expected = translations.get(value, value)
                        self.assertEqual(ru_text, "< " + expected.center(12) + " >")
                        self.assertEqual(len(ru_text), 16, "live video button sizing must stay fixed")
                    elif text.startswith("["):
                        value = text[1:-1].strip()
                        expected = translations["UNBOUND"] if value == "UNBOUND" else value
                        self.assertEqual(ru_text, "[" + expected.center(8) + "]")
                        self.assertEqual(len(ru_text), 10, "binding hit rectangles must stay fixed")
                    elif text.startswith("PAGE "):
                        self.assertEqual(ru_text, translations["PAGE"] + text[4:])
                    else:
                        self.assertEqual(ru_text, translations[text])
                        decoded = ru_text.encode("latin1").decode("cp1251")
                        self.assertTrue(any("А" <= c <= "Я" or c == "Ё" for c in decoded), text)
                        self.assertEqual(decoded, decoded.upper())
                        translated_controls += 1
            self.assertGreater(translated_controls, 75, "new PC menu text was not translated")

    def test_source_hashes_pin_menu_and_localized_archive(self):
        self.assertEqual(menu_source_hashes(self.source, self.archive),
                         hashlib.sha256(self.source).hexdigest() + "\n" +
                         hashlib.sha256(self.archive).hexdigest() + "\n")
        changed = bytearray(self.archive)
        changed[-1] ^= 1
        self.assertEqual(menu_source_hashes(self.source, changed).splitlines()[0],
                         menu_source_hashes(self.source, self.archive).splitlines()[0])
        self.assertNotEqual(menu_source_hashes(self.source, changed).splitlines()[1],
                            menu_source_hashes(self.source, self.archive).splitlines()[1])

    def test_original_round_trip_and_untouched_pages(self):
        for (before, raw), (after, _) in zip(registries(self.source), registries(self.output)):
            self.assertEqual(before.encode(), raw)
            self.assertEqual(len(before.roots) + 6, len(after.roots))
            for original, edited in zip(before.roots, after.roots):
                if before.decode(original)[1] not in ("options_video", "options_subtitles", "options_controller",
                        "MainMenu_NoCheckpoint", "MainMenu_GotCheckpoint", "GAMEMENU_real"):
                    self.assertEqual(tree(before, original), tree(after, edited))

    def test_native_controls_and_navigation(self):
        for registry, _ in registries(self.output):
            page, = [n for n in registry.roots if registry.decode(n) == ("WINDOW", "options_video")]
            props = dict(registry.decode(c) for c in page.children)
            self.assertEqual(props["CLASSNAME"], "CubeMenu_VideoSettings")
            self.assertEqual(props["ACCELLERATOR_1"], "gui_cancel,,cg_prevmenu()")
            self.assertEqual(props["ACCELLERATOR_2"], "gui_back,,cg_prevmenu()")
            buttons = []
            for child in page.children:
                if registry.decode(child)[0] != "WINDOW":
                    continue
                props = dict(registry.decode(c) for c in child.children)
                if props["CLASSNAME"] == "CubeButton":
                    self.assertEqual(props["ALWAYSPAINT"], "1")
                    self.assertIn("RGN", props)
                    buttons.append(props["SCRIPT_PRESSED"])
            self.assertEqual(buttons, ["darkrecomp." + key for key in SETTINGS])
            self.assertIn("darkrecomp.antialiasing", buttons)
            self.assertNotIn("darkrecomp.gamma", buttons)
            self.assertIn("darkrecomp.language", buttons)
            self.assertIn("darkrecomp.anisotropy", buttons)
            self.assertIn("darkrecomp.aspect", buttons)
            self.assertNotIn("darkrecomp.subtitle_scale", buttons)
            self.assertEqual(buttons[:2], ["darkrecomp.brightness", "darkrecomp.fov"])

    def test_aspect_mode_is_visible_and_restart_applied(self):
        for registry, _ in registries(self.output):
            page, = [n for n in registry.roots if registry.decode(n) == ("WINDOW", "options_video")]
            controls = [dict(registry.decode(c) for c in window.children)
                        for window in page.children if registry.decode(window)[0] == "WINDOW"]
            label, = [c for c in controls if c.get("RGN") == "1,16,10,1"]
            button, = [c for c in controls if c.get("SCRIPT_PRESSED") == "darkrecomp.aspect"]
            self.assertEqual(button["RGN"], "11,16,8,1")
            self.assertEqual(button["CLASSNAME"], "CubeButton")
            self.assertTrue(button["TEXT"].startswith("sc, < "))
            self.assertTrue(label["TEXT"].startswith("sc, "))
            self.assertLessEqual(len(label["TEXT"]) - 4, 20)
            self.assertIn("sc, RESTART FOR LANGUAGE AND SOME MODES",
                          [c.get("TEXT") for c in controls])

    def test_light_flicker_reduction_is_visible_and_opt_in(self):
        for registry, _ in registries(self.output):
            page, = [n for n in registry.roots if registry.decode(n) == ("WINDOW", "options_video")]
            controls = [dict(registry.decode(c) for c in window.children)
                        for window in page.children if registry.decode(window)[0] == "WINDOW"]
            label, = [c for c in controls if c.get("TEXT") == "sc, REDUCE FLICKER"]
            button, = [c for c in controls if c.get("SCRIPT_PRESSED") == "darkrecomp.reduce_light_flicker"]
            self.assertEqual(label["RGN"], "1,17,10,1")
            self.assertEqual(button["RGN"], "11,17,8,1")
            self.assertEqual(button["CLASSNAME"], "CubeButton")
            self.assertEqual(button["ALWAYSPAINT"], "1")
            self.assertEqual(button["TEXT"], "sc, < " + "OFF".center(12) + " >")

    def test_exit_confirmation_and_keyboard_entry_preserve_original_controls(self):
        for (before, _), (after, _) in zip(registries(self.source), registries(self.output)):
            self.assertEqual(after.root_hashes[:len(before.roots) * 2], before.root_hashes[:len(before.roots) * 2])
            for index, root in enumerate(after.roots):
                h = 5381
                for c in after.decode(root)[0].lower().encode("latin1"):
                    h = (h * 33 + (c if c < 128 else c - 256)) & 0xffffffff
                self.assertEqual(struct.unpack_from("<H", after.root_hashes, index * 2)[0], (h - 5381) & 0xffff)
            for name in ("MainMenu_NoCheckpoint", "MainMenu_GotCheckpoint", "GAMEMENU_real", "options_controller"):
                original, = [n for n in before.roots if before.decode(n) == ("WINDOW", name)]
                edited, = [n for n in after.roots if after.decode(n) == ("WINDOW", name)]
                previous = [tree(before, n) for n in original.children]
                added = [n for n in edited.children if tree(after, n) not in previous]
                self.assertEqual(len(added), 6 if name == "options_controller" else 1)
                self.assertEqual([tree(after, n) for n in edited.children if n not in added], previous)
                entry, = [n for n in added if dict(after.decode(c) for c in n.children).get("SCRIPT_PRESSED") ==
                          ("darkrecomp.keybindings" if name == "options_controller"
                           else "cg_submenu('darkrecomp_exit_confirm')")]
                props = dict(after.decode(n) for n in entry.children)
                self.assertEqual(props["CLASSNAME"], "CubeButton")
                self.assertEqual(props["SCRIPT_PRESSED"], "darkrecomp.keybindings" if name == "options_controller"
                                 else "cg_submenu('darkrecomp_exit_confirm')")
                x, y, w, h = map(int, props["RGN"].split(","))
                self.assertLessEqual(x + w, 20)
                self.assertLessEqual(y + h, 20)
            confirm, = [n for n in after.roots if after.decode(n) == ("WINDOW", "darkrecomp_exit_confirm")]
            props = dict(after.decode(n) for n in confirm.children)
            self.assertEqual(props["ACCELLERATOR_1"], "gui_cancel,,cg_prevmenu()")
            self.assertEqual(props["ACCELLERATOR_2"], "gui_back,,cg_prevmenu()")
            self.assertEqual(props["DEFAULTLOOKUP"], "", "CubeMenu requires its retail glyph/cell lookup")
            actions = [dict(after.decode(p) for p in n.children).get("SCRIPT_PRESSED")
                       for n in confirm.children if after.decode(n)[0] == "WINDOW"]
            self.assertEqual([a for a in actions if a], ["cg_prevmenu()", "darkrecomp.exit"])

    def test_mouse_sensitivity_is_separate_and_fits_controls_page(self):
        for (before, _), (after, _) in zip(registries(self.source), registries(self.output)):
            source, = [n for n in before.roots if before.decode(n) == ("WINDOW", "options_controller")]
            page, = [n for n in after.roots if after.decode(n) == ("WINDOW", "options_controller")]
            self.assertEqual([before.decode(c) for c in source.children if before.decode(c)[0] != "WINDOW"],
                             [after.decode(c) for c in page.children if after.decode(c)[0] != "WINDOW"])
            controls = [dict(after.decode(c) for c in n.children) for n in page.children
                        if after.decode(n)[0] == "WINDOW"]
            label, = [c for c in controls if c.get("TEXT") == "sc, MOUSE SENSITIVITY"]
            button, = [c for c in controls if c.get("SCRIPT_PRESSED") == "darkrecomp.mouse_sensitivity"]
            help_text, = [c for c in controls if c.get("TEXT") == "sc, ALTERNATE MOVEMENT IS EXPERIMENTAL"]
            self.assertEqual(label["RGN"], "1,17,10,1")
            self.assertEqual(button["RGN"], "11,17,8,1")
            self.assertEqual(button["CLASSNAME"], "CubeButton")
            self.assertEqual(button["ALWAYSPAINT"], "1")
            self.assertEqual(button["TEXT"], "sc, < " + "1.0X".center(12) + " >")
            self.assertEqual(len(button["TEXT"][4:]), 16)
            self.assertNotIn("OPTION", button, "mouse multiplier must not reuse the controller option")
            self.assertEqual(help_text["RGN"], "0,19,20,1")
            for added in (label, button, help_text):
                x, y, width, height = map(int, added["RGN"].split(","))
                self.assertLessEqual(x + width, 20)
                self.assertLessEqual(y + height, 20)
                self.assertLessEqual(len(added["TEXT"][4:]), width * 2)
                for other in controls:
                    if other is added:
                        continue
                    ox, oy, ow, oh = map(int, other["RGN"].split(","))
                    self.assertTrue(x + width <= ox or ox + ow <= x or y + height <= oy or oy + oh <= y,
                                    f"mouse setting overlaps {other}")
            actions = [c for c in controls if c.get("CLASSNAME") in ("CubeButton", "CubeOptionButton")]
            movement, = [c for c in actions if c.get("SCRIPT_PRESSED") == "darkrecomp.movement_style"]
            self.assertEqual(actions[-2:], [button, movement])
            self.assertNotIn("darkrecomp.movement_speed", [c.get("SCRIPT_PRESSED") for c in actions])
            self.assertEqual(movement["RGN"], "9,18,11,1")
            self.assertEqual(movement["ALWAYSPAINT"], "1")
            self.assertEqual(movement["TEXT"], "sc, < " + "ORIGINAL".center(18) + " >")
            keyboard, = [c for c in actions if c.get("SCRIPT_PRESSED") == "darkrecomp.keybindings"]
            invert, = [c for c in actions if c.get("OPTION") == "OPT\\CONTROLLER_INVERTYAXIS"]
            self.assertLess(actions.index(keyboard), actions.index(invert))

    def test_generated_visible_menu_text_uses_caps(self):
        for (before, _), (after, _) in zip(registries(self.source), registries(self.output)):
            originals = {before.decode(root)[1]: root for root in before.roots}
            for root in after.roots:
                name = after.decode(root)[1]
                if name not in ("options_video", "options_subtitles", "options_controller", "MainMenu_NoCheckpoint",
                                "MainMenu_GotCheckpoint", "GAMEMENU_real", "darkrecomp_exit_confirm") and not name.startswith("darkrecomp_keyboard_"):
                    continue
                original_controls = [tree(before, n) for n in originals[name].children
                                     if before.decode(n)[0] == "WINDOW"] if name in originals else []
                generated = [n for n in root.children if after.decode(n)[0] == "WINDOW"
                             and tree(after, n) not in original_controls]
                for window in generated:
                    props = dict(after.decode(c) for c in window.children)
                    if "TEXT" in props:
                        token, text = props["TEXT"].split(",", 1)
                        self.assertIn(token, ("sc", "nc"), "control token must remain unchanged")
                        self.assertEqual(text, text.upper(), name)

    def test_keyboard_pages_cover_both_slots_and_preserve_same_level_navigation(self):
        self.assertEqual(len(KEYBOARD_ACTIONS), 28)
        self.assertEqual(KEYBOARD_ACTIONS[24:26], ("PREV DIALOGUE", "NEXT DIALOGUE"))
        self.assertEqual(KEYBOARD_PRIMARY[24:26], ("3", "4"))
        self.assertEqual(KEYBOARD_SECONDARY[24:26], ("WHEEL UP", "WHEEL DN"))
        self.assertEqual(KEYBOARD_ACTIONS[26:], ("WALK (ALTERNATE)", "POWER RING"))
        self.assertEqual(KEYBOARD_PRIMARY[26:], ("ALT", "V"))
        for registry, _ in registries(self.output):
            covered = []
            keyboard_pages = [n for n in registry.roots if registry.decode(n)[1].startswith("darkrecomp_keyboard_")]
            self.assertEqual(len(keyboard_pages), 5)
            for page_number in range(1, 6):
                page, = [n for n in registry.roots if registry.decode(n) ==
                         ("WINDOW", f"darkrecomp_keyboard_{page_number}")]
                props = dict(registry.decode(c) for c in page.children)
                self.assertEqual(props["CLASSNAME"], "CubeMenu")
                self.assertEqual(props["ID"], f"DARKRECOMP_KEYBOARD_{page_number}")
                self.assertEqual(props["DEFAULTLOOKUP"], "")
                self.assertEqual(props["STYLE"], "HIDDENFOCUS")
                self.assertEqual(props["RGN"], "0,0,640,480")
                self.assertEqual(props["ACCELLERATOR_1"], "gui_cancel,,cg_prevmenu()")
                self.assertEqual(props["ACCELLERATOR_2"], "gui_back,,cg_prevmenu()")
                controls = [dict(registry.decode(c) for c in window.children)
                            for window in page.children if registry.decode(window)[0] == "WINDOW"]
                columns = [("sc, ACTION", "1,6,9,1"), ("sc, PRIMARY", "10,6,5,1"),
                           ("sc, SECONDARY", "15,6,5,1")]
                for text, region in columns:
                    header, = [c for c in controls if c.get("TEXT") == text]
                    self.assertEqual((header["CLASSNAME"], header["RGN"]), ("CubeText", region))
                bindings = [c for c in controls if c.get("SCRIPT_PRESSED", "").startswith("darkrecomp.keyboard.bind.")]
                expected = list(range((page_number - 1) * 6, min(page_number * 6, 28)))
                self.assertEqual([c["SCRIPT_PRESSED"] for c in bindings],
                    [f"darkrecomp.keyboard.bind.{action}.{slot}" for action in expected for slot in range(2)])
                for row, action in enumerate(expected):
                    label, = [c for c in controls if c.get("TEXT") == "sc, " + KEYBOARD_ACTIONS[action]]
                    self.assertEqual(label["RGN"], f"1,{7 + row},9,1")
                    for slot, x, width, values in ((0, 10, 5, KEYBOARD_PRIMARY), (1, 15, 5, KEYBOARD_SECONDARY)):
                        button = bindings[row * 2 + slot]
                        self.assertEqual(button["CLASSNAME"], "CubeButton")
                        self.assertEqual(button["ALWAYSPAINT"], "1")
                        self.assertNotIn("STYLE", button, "binding slots must retain original focusability")
                        self.assertEqual(button["RGN"], f"{x},{7 + row},{width},1")
                        self.assertEqual(button["TEXT"], "sc, [" + values[action].center(8) + "]")
                        self.assertEqual(len(button["TEXT"][4:]), width * 2,
                                         "initial and live key values must retain native hit rectangle width")
                        self.assertEqual(button["TEXT"][4:], button["TEXT"][4:].strip(),
                                         "retail initial TEXT sizing strips leading and trailing whitespace")
                        covered.append((action, slot))
                scripts = {c.get("SCRIPT_PRESSED"): c for c in controls if "SCRIPT_PRESSED" in c}
                previous, following = (page_number - 2) % 5 + 1, page_number % 5 + 1
                self.assertIn(f"cg_switchmenu('darkrecomp_keyboard_{previous}')", scripts)
                self.assertIn(f"cg_switchmenu('darkrecomp_keyboard_{following}')", scripts)
                self.assertFalse(any(script.startswith("cg_submenu") for script in scripts),
                                 "pagination must not stack nested Back levels")
                for action in ("defaults", "save", "cancel"):
                    self.assertIn("darkrecomp.keyboard." + action, scripts)
                self.assertEqual(scripts["darkrecomp.keyboard.save"]["ALWAYSPAINT"], "1")
                self.assertFalse(any(c.get("ID") == "DARKRECOMP_KEYBOARD_STATUS" for c in controls))
                self.assertNotIn("darkrecomp.keyboard.status", scripts)
                self.assertIn(f"sc, PAGE {page_number}/5", [c.get("TEXT") for c in controls])
            self.assertEqual(covered, [(action, slot) for action in range(28) for slot in range(2)])
            self.assertEqual(len(covered), 56)

    def test_metal_keyboard_menu_omits_unavailable_power_ring(self):
        for translations in (None, load_catalog()):
            for registry, _ in registries(compile_menu(self.source, translations, power_ring=False)):
                page, = [n for n in registry.roots if registry.decode(n) == ("WINDOW", "darkrecomp_keyboard_5")]
                controls = [dict(registry.decode(c) for c in window.children)
                            for window in page.children if registry.decode(window)[0] == "WINDOW"]
                bindings = [c["SCRIPT_PRESSED"] for c in controls
                            if c.get("SCRIPT_PRESSED", "").startswith("darkrecomp.keyboard.bind.")]
                self.assertEqual(bindings, [f"darkrecomp.keyboard.bind.{action}.{slot}"
                                            for action in range(24, 27) for slot in range(2)])

    def test_keyboard_columns_and_footer_fit_the_original_cell_grid(self):
        for registry, _ in registries(self.output):
            for page in [n for n in registry.roots if registry.decode(n)[1].startswith("darkrecomp_keyboard_")]:
                rows = {}
                for window in [n for n in page.children if registry.decode(n)[0] == "WINDOW"]:
                    fields = [registry.decode(c) for c in window.children]
                    props = dict(fields)
                    x, y, width, height = map(int, props["RGN"].split(","))
                    self.assertGreaterEqual(x, 0)
                    self.assertGreaterEqual(y, 0)
                    self.assertGreater(width, 0)
                    self.assertGreater(height, 0)
                    self.assertLessEqual(x + width, 20)
                    self.assertLessEqual(y + height, 20)
                    token, text = props["TEXT"].split(", ", 1)
                    self.assertIn(token, ("sc", "nc"))
                    self.assertLessEqual(len(text), width * (2 if token == "sc" else 1))
                    if "SCRIPT_PRESSED" in props:
                        order = [name for name, _ in fields]
                        self.assertLess(order.index("TEXT"), order.index("SCRIPT_PRESSED"))
                        self.assertLess(order.index("TEXT"), order.index("RGN"))
                    for row in range(y, y + height):
                        rows.setdefault(row, []).append((x, x + width))
                for row, spans in rows.items():
                    spans.sort()
                    for left, right in zip(spans, spans[1:]):
                        self.assertLessEqual(left[1], right[0], f"overlapping keyboard controls on row {row}")

    def test_original_gamma_controls_and_page_callbacks_are_preserved(self):
        for (before, _), (after, _) in zip(registries(self.source), registries(self.output)):
            source, = [n for n in before.roots if before.decode(n) == ("WINDOW", "options_video")]
            page, = [n for n in after.roots if after.decode(n) == ("WINDOW", "options_video")]
            original_properties = [before.decode(c) for c in source.children
                                   if before.decode(c)[0] != "WINDOW"]
            self.assertEqual(original_properties, [after.decode(c) for c in page.children
                                                   if after.decode(c)[0] != "WINDOW"])
            def gamma_nodes(registry, parent):
                return [n for n in parent.children if registry.decode(n)[0] == "WINDOW"
                        and dict(registry.decode(c) for c in n.children).get("GROUP") == "gamma"]
            original_gamma, gamma = gamma_nodes(before, source), gamma_nodes(after, page)
            self.assertEqual(len(gamma), 2)
            self.assertEqual([dict(after.decode(c) for c in n.children)["CLASSNAME"] for n in gamma],
                             ["CubeOptionButton", "CubeOptionMeter"])
            for old, new in zip(original_gamma, gamma):
                original_fields = [before.decode(c) for c in old.children if before.decode(c)[0] != "RGN"]
                fields = [after.decode(c) for c in new.children if after.decode(c)[0] != "RGN"]
                self.assertEqual(fields, original_fields)
                props = dict(after.decode(c) for c in new.children)
                self.assertEqual(props["OPTION"], "OPTG\\VIDEO_GAMMA")
                self.assertEqual(props["RGN"], "11,3,8,1")
                self.assertNotIn("SCRIPT_PRESSED", props)
            steps = dict(after.decode(c) for c in gamma[0].children)["STEPS"]
            self.assertEqual(steps[0], 5)
            self.assertEqual(struct.unpack(after.endian + "I", steps[1])[0], 12)
            texts = [after.decode(c)[1] for n in page.children for c in n.children
                     if after.decode(c)[0] == "TEXT"]
            self.assertIn("sc, §LMENU_GAMMA", texts)
            self.assertNotIn("sc, Gamma: lower is darker; 1.00 is neutral", texts)

    def test_original_color_profile_controls_are_preserved(self):
        for (before, _), (after, _) in zip(registries(self.source), registries(self.output)):
            source, = [n for n in before.roots if before.decode(n) == ("WINDOW", "options_video")]
            page, = [n for n in after.roots if after.decode(n) == ("WINDOW", "options_video")]
            profiles = dict(after.decode(c) for c in page.children)["NUMBEROFPROFILES"]
            self.assertEqual(profiles[0], 5)
            self.assertEqual(struct.unpack(after.endian + "I", profiles[1])[0], 7)

            def profile_nodes(registry, parent, group):
                return [n for n in parent.children if registry.decode(n)[0] == "WINDOW"
                        and dict(registry.decode(c) for c in n.children).get("GROUP") == group]

            original_controls = profile_nodes(before, source, "cableprofile")
            controls = profile_nodes(after, page, "colorprofile")
            self.assertEqual(len(controls), 2)
            self.assertEqual([dict(after.decode(c) for c in n.children)["CLASSNAME"] for n in controls],
                             ["CubeOptionButton", "CubeText"])
            for old, new in zip(original_controls, controls):
                fields = [after.decode(c) for c in new.children]
                props = dict(fields)
                allowed_changes = {"RGN", "GROUP"}
                self.assertEqual(props["GROUP"], "colorprofile")
                if props["CLASSNAME"] == "CubeOptionButton":
                    self.assertEqual(props["STYLE"], "HIDDENFOCUS")
                    self.assertNotIn("TEXT", props)
                    order = [name for name, _ in fields]
                    self.assertEqual(order.count("STYLE"), 1)
                    # Geometry loading uses a name-hash lookup, unlike the
                    # sequential registry-property parser. STYLE must remain
                    # reachable in the original sorted property hash list.
                    hashes = list(struct.unpack("<" + "H" * len(fields), new.hashes[:len(fields) * 2]))
                    self.assertEqual(hashes, sorted(hashes))
                    allowed_changes.add("STYLE")
                self.assertEqual([field for field in fields if field[0] not in allowed_changes],
                                 [before.decode(c) for c in old.children if before.decode(c)[0] not in ("RGN", "GROUP")])
                self.assertEqual(props["RGN"], "1,5,18,1")
                self.assertNotIn("SCRIPT_PRESSED", props)
            button, selected = [dict(after.decode(c) for c in n.children) for n in controls]
            self.assertEqual(button["OPTION"], "OPTG\\VIDEO_CABLEPROFILE")
            self.assertEqual(button["OPTIONLIST"], "OPTG\\VIDEO_CABLEPROFILELIST")
            self.assertEqual(selected["TEXT"], "sc, §ROPTG\\VIDEO_CABLEPROFILESELECTED")
            self.assertEqual(selected["ALWAYSPAINT"], "true")
            self.assertEqual(selected["RGN"], button["RGN"], "selected profile paints inside its button")

            def profile_label(registry, parent):
                label, = [n for n in parent.children if registry.decode(n)[0] == "WINDOW"
                          and dict(registry.decode(c) for c in n.children).get("TEXT") ==
                          "sc, §LMENU_VIDEO_CABLEPROFILE"]
                return label

            old_label, label = profile_label(before, source), profile_label(after, page)
            self.assertEqual([after.decode(c) for c in label.children if after.decode(c)[0] != "RGN"],
                             [before.decode(c) for c in old_label.children if before.decode(c)[0] != "RGN"])
            self.assertEqual(dict(after.decode(c) for c in label.children)["RGN"], "1,4,18,1")

    def test_language_selection_is_visible_with_restart_help(self):
        for registry, _ in registries(self.output):
            page, = [n for n in registry.roots if registry.decode(n) == ("WINDOW", "options_video")]
            controls = [dict(registry.decode(c) for c in window.children)
                        for window in page.children if registry.decode(window)[0] == "WINDOW"]
            label, = [c for c in controls if c.get("TEXT") == "sc, LANGUAGE"]
            button, = [c for c in controls if c.get("SCRIPT_PRESSED") == "darkrecomp.language"]
            self.assertEqual(label["RGN"], "1,14,10,1")
            self.assertEqual(button["RGN"], "11,14,8,1")
            self.assertEqual(button["TEXT"], "sc, <    SYSTEM    >")
            self.assertEqual(button["CLASSNAME"], "CubeButton")
            self.assertEqual(button["ALWAYSPAINT"], "1")
            self.assertIn("sc, RESTART FOR LANGUAGE AND SOME MODES", [c.get("TEXT") for c in controls])

    def test_subtitle_size_is_visible_and_keeps_the_original_value_button_width(self):
        for registry, _ in registries(self.output):
            page, = [n for n in registry.roots if registry.decode(n) == ("WINDOW", "options_subtitles")]
            controls = [dict(registry.decode(c) for c in window.children)
                        for window in page.children if registry.decode(window)[0] == "WINDOW"]
            labels = [c for c in controls if c.get("TEXT") == "sc, SUBTITLE SIZE"]
            buttons = [c for c in controls if c.get("SCRIPT_PRESSED") == "darkrecomp.subtitle_scale"]
            self.assertEqual(len(labels), 1, "Subtitle Size must be in the subtitle menu")
            self.assertEqual(len(buttons), 1, "Subtitle Size must be adjustable in the subtitle menu")
            label, button = labels[0], buttons[0]
            self.assertEqual(label["RGN"], "2,15,8,1")
            self.assertEqual(label["ID"], "DARKRECOMP_SUBTITLE_SIZE")
            self.assertEqual(label["ALWAYSPAINT"], "1")
            self.assertEqual(button["RGN"], "11,15,8,1")
            self.assertEqual(button["TEXT"], "sc, < " + "100%".center(12) + " >")
            self.assertEqual(button["CLASSNAME"], "CubeButton")
            self.assertEqual(button["ALWAYSPAINT"], "1")
            self.assertNotIn("OPTION", button, "subtitle size must not change retail subtitle on/off")
            self.assertNotIn("GROUP", button)
            footer, = [c for c in controls if c.get("ID") == "DARKRECOMP_SUBTITLE_HELP"]
            self.assertEqual(footer["ALWAYSPAINT"], "1")
            self.assertEqual((footer["TEXT"], footer["RGN"]),
                             ("sc, LEFT/RIGHT: CHANGE; CONFIRM: NEXT", "0,19,20,1"))
            locations = [registry.decode(root)[1] for root in registry.roots
                         for child in root.children for prop in child.children
                         if registry.decode(prop) == ("SCRIPT_PRESSED", "darkrecomp.subtitle_scale")]
            self.assertEqual(locations, ["options_subtitles"], "Subtitle Size must occur only once")

    def test_subtitle_menu_retains_original_controls_and_focus_order(self):
        for (before, _), (after, _) in zip(registries(self.source), registries(self.output)):
            source, = [n for n in before.roots if before.decode(n) == ("WINDOW", "options_subtitles")]
            page, = [n for n in after.roots if after.decode(n) == ("WINDOW", "options_subtitles")]
            self.assertEqual([tree(before, child) for child in source.children],
                             [tree(after, child) for child in page.children[:len(source.children)]])
            added = [dict(after.decode(prop) for prop in child.children)
                     for child in page.children[len(source.children):]]
            self.assertEqual([c["CLASSNAME"] for c in added], ["CubeText", "CubeButton", "CubeText"])
            controls = [dict(after.decode(prop) for prop in child.children)
                        for child in page.children if after.decode(child)[0] == "WINDOW"]
            focusable = [c for c in controls if c.get("CLASSNAME") in ("CubeOptionButton", "CubeButton")]
            self.assertEqual([c.get("OPTION") for c in focusable[:-1]],
                             ["OPT\\GAME_SUBTITLE_" + category for category in
                              ("INTERACTIVE", "CUTSCENE", "CASUAL", "FIGHTING", "DARKNESS")])
            self.assertEqual(focusable[-1]["SCRIPT_PRESSED"], "darkrecomp.subtitle_scale")
            for control in added:
                x, y, width, height = map(int, control["RGN"].split(","))
                self.assertGreater(width, 0)
                self.assertLessEqual(x + width, 20)
                self.assertLessEqual(y + height, 20)
                self.assertLessEqual(len(control["TEXT"][4:]), width * 2)
                for other in controls:
                    if other == control:
                        continue
                    ox, oy, ow, oh = map(int, other["RGN"].split(","))
                    self.assertTrue(x + width <= ox or ox + ow <= x or y + height <= oy or oy + oh <= y,
                                    f"subtitle size control overlaps {other}")

    def test_value_columns_and_help_fit_the_original_cell_grid(self):
        for registry, _ in registries(self.output):
            page, = [n for n in registry.roots if registry.decode(n) == ("WINDOW", "options_video")]
            windows = [n for n in page.children if registry.decode(n)[0] == "WINDOW"]
            rows = {}
            for window in windows:
                fields = [registry.decode(c) for c in window.children]
                props = dict(fields)
                x, y, width, height = map(int, props["RGN"].split(","))
                self.assertGreater(width, 0)
                self.assertLessEqual(x + width, 20)
                self.assertLessEqual(y + height, 20)
                if y == 0:
                    continue # Original localized heading.
                self.assertEqual(height, 1)
                if "TEXT" in props:
                    self.assertTrue(props["TEXT"].startswith("sc, "))
                    # Original option labels and selected values use localization/registry references.
                    if not props["TEXT"].startswith("sc, §"):
                        self.assertLessEqual(len(props["TEXT"][4:]), width * 2)
                if props["CLASSNAME"] == "CubeButton":
                    order = [key for key, _ in fields]
                    self.assertLess(order.index("TEXT"), order.index("SCRIPT_PRESSED"))
                    self.assertLess(order.index("TEXT"), order.index("RGN"))
                    self.assertEqual((x, width), (11, 8))
                    self.assertEqual(len(props["TEXT"][4:]), width * 2,
                                     "initial value must reserve the same glyph width as live values")
                    if props["SCRIPT_PRESSED"] == "darkrecomp.fov":
                        # Original TEXT parsing must see visible glyphs while
                        # it establishes the pointer/focus rectangle. Runtime
                        # painting replaces the text with the native meter.
                        self.assertIn("ORIGINAL", props["TEXT"])
                        self.assertEqual(len(props["TEXT"][4:]), 16)
                    else:
                        self.assertTrue(props["TEXT"].startswith("sc, < ") and props["TEXT"].endswith(" >"))
                # Retail option values paint inside their option button's region.
                overlay = props["CLASSNAME"] == "CubeOptionMeter" or (
                    props["CLASSNAME"] == "CubeText" and props.get("GROUP") == "colorprofile")
                if not overlay:
                    rows.setdefault(y, []).append((x, x + width))
            for y, intervals in rows.items():
                intervals.sort()
                for left, right in zip(intervals, intervals[1:]):
                    self.assertLessEqual(left[1], right[0], f"overlapping columns on row {y}")
            for y in range(2, 5 + len(SETTINGS)):
                self.assertEqual(rows[y], [(1, 19)] if y in (4, 5) else [(1, 11), (11, 19)])

    def test_chunk_bounds_and_original_hash_algorithm(self):
        for registry, _ in registries(self.output):
            visited = set()
            def visit(n):
                if not n.flags & 1 or (n.chunk, n.descriptor >> 16) in visited:
                    return
                visited.add((n.chunk, n.descriptor >> 16))
                a, b, c = registry.headers[n.chunk]
                stride = 4 if n.descriptor & 1 else 3
                end = (n.descriptor >> 16) + (len(n.children) + 1) // 2 + len(n.children) * stride
                self.assertLessEqual(end, a * 4 + b * 3 + c)
                for i, child in enumerate(n.children):
                    h = 5381
                    for char in registry.decode(child)[0].lower().encode("latin1"):
                        h = (h * 33 + (char if char < 128 else char - 256)) & 0xffffffff
                    self.assertEqual(struct.unpack_from("<H", n.hashes, i * 2)[0], (h - 5381) & 0xffff)
                    if child.flags & 1:
                        self.assertEqual(stride, 4)
                    visit(child)
            for root in registry.roots:
                visit(root)

    def test_startup_archive_serves_the_native_menu(self):
        original = archive_reads(self.archive)
        packed = archive_reads(compile_menu_archive(self.archive, self.source, self.output))
        self.assertEqual(original.keys(), packed.keys())
        for name in original:
            if name != "gui\\cubewnd.xcr":
                self.assertEqual(original[name], packed[name], name)
        metadata, reads = packed["gui\\cubewnd.xcr"]
        self.assertEqual(metadata[0], len(self.output))
        self.assertEqual(metadata[1:], original["gui\\cubewnd.xcr"][0][1:])

        def read(offset, length):
            for start, chunk in reads:
                if start <= offset and offset + length <= start + len(chunk):
                    return chunk[offset - start:offset - start + length]
            self.fail("startup cache is missing a menu read")
        # The engine reads the MOS header, directory, then XCR_BE entirely
        # from this archive. A loose-file-only edit leaves the old page here.
        header = read(0, 0x90)
        self.assertEqual(read(0, 0x30), header[:0x30])
        offset, size = struct.unpack_from("<II", header, 0x80)
        payload = read(offset, size)
        self.assertEqual(payload, self.output[offset:offset + size])
        registry = Registry(payload, ">")
        page, = [n for n in registry.roots if registry.decode(n) == ("WINDOW", "options_video")]
        self.assertEqual(dict(registry.decode(c) for c in page.children)["CLASSNAME"], "CubeMenu_VideoSettings")
        scripts = [registry.decode(prop)[1] for child in page.children for prop in child.children
                   if registry.decode(prop)[0] == "SCRIPT_PRESSED"]
        self.assertEqual(scripts, ["darkrecomp." + key for key in SETTINGS])
        self.assertNotIn("darkrecomp.subtitle_scale", scripts)
        subtitle_page, = [n for n in registry.roots if registry.decode(n) == ("WINDOW", "options_subtitles")]
        subtitle_scripts = [registry.decode(prop)[1] for child in subtitle_page.children for prop in child.children
                            if registry.decode(prop)[0] == "SCRIPT_PRESSED"]
        self.assertEqual(subtitle_scripts, ["darkrecomp.subtitle_scale"],
                         "startup cache must contain the moved subtitle setting")
        dialogue_page, = [n for n in registry.roots if registry.decode(n) == ("WINDOW", "darkrecomp_keyboard_5")]
        dialogue_scripts = [registry.decode(prop)[1] for child in dialogue_page.children for prop in child.children
                            if registry.decode(prop)[0] == "SCRIPT_PRESSED"
                            and registry.decode(prop)[1].startswith("darkrecomp.keyboard.bind.")]
        self.assertEqual(dialogue_scripts, [f"darkrecomp.keyboard.bind.{action}.{slot}"
                                      for action in (24, 25, 26, 27) for slot in range(2)],
                         "startup cache must include dialogue, movement and power ring bindings")
        profiles = [dict(registry.decode(prop) for prop in child.children)
                    for child in page.children if registry.decode(child)[0] == "WINDOW"
                    and dict(registry.decode(prop) for prop in child.children).get("GROUP") == "colorprofile"]
        self.assertEqual([p["CLASSNAME"] for p in profiles], ["CubeOptionButton", "CubeText"])
        self.assertEqual(profiles[0]["OPTION"], "OPTG\\VIDEO_CABLEPROFILE")
        self.assertEqual(profiles[1]["TEXT"], "sc, §ROPTG\\VIDEO_CABLEPROFILESELECTED")


if __name__ == "__main__":
    unittest.main()
