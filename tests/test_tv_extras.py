"""Synthetic TV registry, cache and private-output contracts. No media required."""
import argparse
import os
from pathlib import Path
import struct
import sys
import tempfile
import unittest
import zlib
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import import_tv_extras as tv


def example():
    data = bytearray(0x90)
    for entry, endian in tv.ENTRIES:
        reg = tv.Registry(struct.pack("<I9I", 2, *([0] * 9)), endian)
        writer = tv.ChannelWriter(reg)
        stock = writer.node("SURFACE", "Video_First", [writer.node("FPS", 23.976)])
        channel = writer.node("CHANNEL", "ToonTV", [writer.node("LOGO", "logo"), stock])
        reg.roots = [writer.node("TELEVISION", "tv", [channel])]
        reg.root_hashes = bytes(4)
        tv.pack_arrays(reg)
        payload = reg.encode()
        struct.pack_into("<III", data, entry + 32, len(data), len(payload), 0x203)
        data.extend(payload)
    return bytes(data)


class TvExtras(unittest.TestCase):
    def test_append_preserves_stock_order_and_properties(self):
        data = example()
        extra = tv.Programme("ToonTV", "Video_Second")
        for entry, endian in tv.ENTRIES:
            before = tv.decode(data, entry, endian)
            after = tv.decode(tv.expand_registry(data, [extra]), entry, endian)
            self.assertEqual(before.headers[0], after.headers[0])
            self.assertTrue(after.pools[-1].startswith(before.pools[-1]))
            channel = tv.channels(after)[1]["ToonTV"]
            self.assertEqual(tv.surfaces(after, channel), ["Video_First", "Video_Second"])
            self.assertEqual(after.decode(channel.children[0]), ("LOGO", "logo"))
            self.assertTrue(all(n.flags & 1 for n in channel.children))
            self.assertEqual(channel.children[0].descriptor, 0)
            self.assertEqual(channel.children[0].children, [])
            for surface, fps in zip(channel.children[1:], (23.976, 30.0)):
                self.assertEqual(after.decode(surface.children[0]),
                                 ("FPS", (6, struct.pack(endian + "f", fps))))

    def test_bonus_first_keeps_credits_and_frame_rates_attached(self):
        extra = [tv.Programme("ToonTV", "Video_Second"), tv.Programme("ToonTV", "Video_Third")]
        original = example()
        default = tv.expand_registry(original, extra)
        self.assertEqual(default, tv.expand_registry(original, extra, order="append"))
        result = tv.expand_registry(original, extra, order="bonus-first")
        for entry, endian in tv.ENTRIES:
            reg = tv.decode(result, entry, endian)
            channel = tv.channels(reg)[1]["ToonTV"]
            self.assertEqual(reg.decode(channel.children[0]), ("LOGO", "logo"))
            self.assertEqual(tv.surfaces(reg, channel), ["Video_Second", "Video_Third", "Video_First"])
            for node, fps in zip(channel.children[1:], (30.0, 30.0, 23.976), strict=True):
                self.assertEqual(reg.decode(node.children[0]), ("FPS", (6, struct.pack(endian + "f", fps))))
        self.assertEqual(original, example())

    def test_ps3_schedule_inserts_only_selected_additions(self):
        names = ["Video_Second", "Video_Third", "Video_Fourth"]
        added = [tv.Programme("ToonTV", name) for name in names]
        reference = tv.expand_registry(example(), added)
        stock = tv.expand_registry(example(), [added[-1]])
        result = tv.expand_registry(stock, [added[1]], order="ps3", ps3=reference)
        for entry, endian in tv.ENTRIES:
            reg = tv.decode(result, entry, endian)
            channel = tv.channels(reg)[1]["ToonTV"]
            self.assertEqual(tv.surfaces(reg, channel), ["Video_First", "Video_Third", "Video_Fourth"])
            self.assertEqual(reg.decode(channel.children[0]), ("LOGO", "logo"))

    def test_rejects_incomplete_or_ambiguous_schedules(self):
        extra = tv.Programme("ToonTV", "Video_Second")
        with self.assertRaisesRegex(ValueError, "requires the PS3 registry"):
            tv.expand_registry(example(), [extra], order="ps3")
        with self.assertRaisesRegex(ValueError, "preserve"):
            tv.expand_registry(example(), [extra], order="ps3", ps3=example())
        with self.assertRaisesRegex(ValueError, "Duplicate"):
            tv.expand_registry(example(), [extra, extra], order="bonus-first")
        with self.assertRaisesRegex(ValueError, "Duplicate"):
            tv.expand_registry(example(), [tv.Programme("ToonTV", "Video_First")])
        for bad in (["A", "C", "C", "B"], ["A", "B"], ["B", "C", "A"]):
            with self.assertRaises(ValueError):
                tv.programme_order(["A", "B"], ["C"], "ps3", bad)

    def test_leaf_count_controls_shared_array_traversal(self):
        reg = tv.decode(example(), *tv.ENTRIES[0])
        writer = tv.ChannelWriter(reg)
        leaf = writer.node("LABEL", "name")
        leaf.flags |= 1
        leaf.children = [writer.node("OTHER", "unrelated")]
        self.assertFalse(writer.copy(leaf).children)
        reg.headers[-1] = [16383, 0, 0]
        with self.assertRaisesRegex(ValueError, "exceeds its chunk"):
            writer.node("CHANNEL", "overflow", [leaf])
    def test_prefetch_replacement_preserves_neighbour_and_moves_offsets(self):
        names = b"waves_xenon\\streamed_tv.xwc\0surfaces\\compiledsurfaces.xsu\0registry\\sv.xcr\0"
        original = example()
        replacement = tv.expand_registry(original, [tv.Programme("ToonTV", "Video_B")])

        def bank(path, voice, strings):
            header = bytearray(48)
            table = bytearray(9 * 48)
            start = len(header) + len(voice)
            struct.pack_into("<Q", header, 24, start + len(strings))
            table[96:104] = b"STRINGS\0"
            struct.pack_into("<I", table, 96 + 32, start)
            path.write_bytes(header + voice + strings + table)
            return path

        with tempfile.TemporaryDirectory() as folder:
            old = bank(Path(folder) / "old", b"audio", b"strings")
            new = bank(Path(folder) / "new", b"audio and more audio", b"extended strings")
            fixed = (9, [(2, b"surface")])

            def cache(reg, audio):
                files, blocks, stream = bytearray(), bytearray(), bytearray()
                items = zip(names.split(b"\0"), (tv.bank_reads(audio), fixed, tv.registry_reads(reg)))
                for index, (name, (length, reads)) in enumerate(items):
                    first = len(blocks) // 20
                    last = first + len(reads) - 1
                    files.extend(struct.pack("<6I", names.index(name), first, last, length, 7, 9))
                    for i, (offset, data) in enumerate(reads, first):
                        link = i + 1 if i != last else 0xffffffff
                        blocks.extend(struct.pack("<5I", link, index, len(data), offset, len(stream)))
                        stream.extend(data)
                return (struct.pack("<II", 0x101, len(names)) + names + struct.pack("<I", 3) + files
                        + struct.pack("<I", 10) + blocks + zlib.compress(stream, level=6))

            raw = cache(original, old)
            result = tv.tv_archive(raw, original, replacement, old, new)
            self.assertEqual(result, cache(replacement, new))
            for bad in (raw[:5], raw[:20], raw[:-1], raw.replace(b"sv.xcr", b"sv.zzz"), raw + b"x"):
                with self.assertRaisesRegex(ValueError, "cache"):
                    tv.tv_archive(bad, original, replacement, old, new)
            with self.assertRaisesRegex(ValueError, "differs"):
                tv.tv_archive(raw, bytes([1]) + original[1:], replacement, old, new)
            new.write_bytes(new.read_bytes()[:-1])
            with self.assertRaisesRegex(ValueError, "directory"):
                tv.tv_archive(raw, original, replacement, old, new)

    def test_pack_arrays_preserves_sharing_and_removes_holes(self):
        reg = tv.decode(example(), *tv.ENTRIES[0])
        channel = tv.channels(reg)[1]["ToonTV"]
        surface = channel.children[-1]
        other = tv.Node(surface.chunk, surface.flags, surface.descriptor, surface.hashes, surface.children)
        writer = tv.ChannelWriter(reg)
        extra = writer.node("SURFACE", "Video_New", [writer.node("FPS", 30.0)])
        reg.set_children(channel, [extra, surface, other])
        tv.pack_arrays(reg)
        self.assertEqual(surface.descriptor, other.descriptor)
        self.assertLess(extra.descriptor >> 16, surface.descriptor >> 16)
        self.assertEqual(reg.headers[1], [4, 2, 5])
        check = tv.Registry(reg.encode(), reg.endian)
        a, b = tv.channels(check)[1]["ToonTV"].children[-2:]
        self.assertIs(a.children, b.children)
        self.assertEqual(check.encode(), reg.encode())

    def test_selection_cannot_inject_paths_or_change_order(self):
        items = [tv.Programme("ToonTV", "Video_A"), tv.Programme("KO", "Video_B")]
        self.assertEqual(tv.select(items, ["B", "VIDEO_A", "a"]), items)
        self.assertEqual(tv.select(items, ["A"]), items[:1])
        with self.assertRaises(ValueError):
            tv.select(items, ["../a"])

    def test_output_must_be_fresh_and_outside_either_dump(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder).resolve()
            xbox, ps3 = root / "game", root / "disc"
            xbox.mkdir()
            ps3.mkdir()
            args = argparse.Namespace(xbox=xbox, ps3=ps3, list=False, program=[])
            with mock.patch.object(tv, "verified"), mock.patch.object(tv, "additions", return_value=[]):
                for name in (xbox / "output", ps3 / "output", root, root / "game/../disc/output"):
                    args.output = name
                    with self.assertRaisesRegex(ValueError, "outside both"):
                        tv.build(args)
            self.assertEqual(list(xbox.iterdir()) + list(ps3.iterdir()), [])

    def test_rejects_links_without_following_them(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder).resolve()
            try:
                os.symlink("missing", path / "link")
            except OSError as err:
                self.skipTest(str(err))
            with self.assertRaisesRegex(ValueError, "Link"):
                list(tv.payload(path))


if __name__ == "__main__":
    unittest.main()
