#!/usr/bin/env python3
"""Build a private expanded TV lineup from two extracted copies of the game."""
import argparse
from dataclasses import dataclass
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import stat
import struct
import subprocess
import sys

from compile_video_menu import Node, Registry, registry_reads, replace_cached_reads

# These edits depend on the exact original channel trees, material bindings
# and startup cache. Fail closed before decoding an unknown registry.
XBOX_SV = "7eca5d65a74610f9a4d44ea28bd509a153dd0ed70c78900dcefc9aac9c135ba0"
PS3_SV = "b104872041dde1bbb6f5ee1616a2ac9d2f14aad3310aacea716890994a217be7"
XBOX_CACHE = "fd27551c5b70b5712e8a11548b8fb1b2ea7ac7832930a6982afbef80329d9c67"
REGISTRY = Path("Content/Registry/Sv.xcr")
CACHE = Path("Content/Xdf/GameContext_Create.XDF")
BANK = Path("Content/Waves_Xenon/Streamed_TV.xwc")
VIDEOS = Path("Content/Videos/Theora/DarknessTV/Xenon")
PS3_MOVIES = Path("VIDEOS/PROFILEMAIN/DARKNESSTV/MOVIESANDTV")
TEMPLATES = {
    "ToonTV": "ToonTV/Popeye_AHaulInOne.ogg",
    "SciFi": "SciFi/FlashGordonSpaceSoldiers_E01.ogg",
    "Timeless": "Timeless/TheManWithTheGoldenArm.ogg",
    "KO": "Ko/TheStreetFighter.ogg",
}
ENTRIES = ((0x30, "<"), (0x60, ">"))


@dataclass(frozen=True)
class Programme:
    channel: str
    surface: str

    @property
    def wave(self):
        return self.surface.lower()

    @property
    def video(self):
        return (VIDEOS / TEMPLATES[self.channel]).with_name(self.surface[6:] + ".ogg")

    @property
    def source(self):
        return PS3_MOVIES / (self.surface[6:].upper() + ".M2V")

    @property
    def fps(self):
        return 30000 / 1001 if self.channel == "SciFi" else 30.0


def decode(data, entry, endian):
    offset, size, version = struct.unpack_from("<III", data, entry + 32)
    if version != 0x203 or offset < 0x90 or offset + size > len(data):
        raise ValueError("Unexpected television registry layout")
    payload = data[offset:offset + size]
    reg = Registry(payload, endian)
    if reg.encode() != payload:
        raise ValueError("Cannot round-trip the television registry")
    return reg


def channels(reg):
    root, = [n for n in reg.roots if reg.decode(n)[0] == "TELEVISION"]
    return root, {reg.decode(n)[1]: n for n in root.children}


def surfaces(reg, channel):
    return [reg.decode(n)[1] for n in channel.children if reg.decode(n)[0] == "SURFACE"]


def additions(xbox, ps3):
    xb = decode(xbox, *ENTRIES[0])
    ps = decode(ps3, *ENTRIES[0])
    _, original = channels(xb)
    _, other = channels(ps)
    result = []
    for name in TEMPLATES:
        stock = surfaces(xb, original[name])
        for value in surfaces(ps, other[name]):
            if value not in stock:
                if not re.fullmatch(r"Video_[a-zA-Z0-9_]+", value):
                    raise ValueError("Unexpected TV surface name")
                result.append(Programme(name, value))
    if len(result) != 20 or len({p.wave for p in result}) != 20:
        raise ValueError("Unexpected differences between television schedules")
    return result


class ChannelWriter:
    """Serialize changed channel subtrees into the last existing XCR chunk.

    The TV chunk has only 21 free child words. XCR allows children in later
    chunks, so keep all existing allocations and append just these subtrees.
    """
    def __init__(self, reg):
        self.reg = reg
        self.chunk = len(reg.headers) - 1
        self.pool = reg.pools[self.chunk]
        self.names = {}

    def text(self, value):
        self.pool.extend(bytes(-len(self.pool) % 4))
        start = len(self.pool)
        self.pool.extend(struct.pack(self.reg.endian + "H", 2) + value.encode("ascii") + b"\0")
        self.pool.extend(bytes(-len(self.pool) % 2))
        return start

    def node(self, key, value, children=()):
        if key not in self.names:
            self.names[key] = self.text(key) // 2
        if key == "FPS":
            self.pool.extend(bytes(-len(self.pool) % 4))
            handle = len(self.pool)
            self.pool.extend(struct.pack(self.reg.endian + "f", value))
            kind = 12
        else:
            address = self.text(value)
            handle = len(self.pool)
            self.pool.extend(struct.pack(self.reg.endian + "H", address // 4))
            kind = 2
        index = len(self.pool) // 2
        if index + 2 > 65536:
            raise ValueError("Not enough room for TV strings")
        self.pool.extend(struct.pack(self.reg.endian + "HH", kind, handle // 2))
        n = Node(self.chunk, self.names[key] | (index << 16), children=[])
        if children:
            # Every entry of a strided array has a descriptor, including
            # label and logo leaves next to a programme carrying FPS.
            if any(child.flags & 1 for child in children):
                for child in children:
                    child.flags |= 1
            self.reg.set_children(n, children)
        return n

    def copy(self, old):
        key, value = self.reg.decode(old)
        if key == "FPS" and value[0] == 6:
            value, = struct.unpack(self.reg.endian + "f", value[1])
        elif key not in ("LOGO", "LABEL", "SURFACE") or not isinstance(value, str):
            raise ValueError(f"Unknown TV property {key}")
        # Strided arrays also store a zero descriptor on leaves. Their
        # offset can alias a different array in the shared-node decoder.
        count = (old.descriptor & 0xffff) >> 1
        return self.node(key, value, [self.copy(n) for n in old.children[:count]])


def pack_arrays(reg):
    """Lay out shared child arrays in the order the native reader allocates them."""
    headers = [[0, 0, 0] for _ in reg.headers]
    allocated = {}

    def reserve(chunk, count, wide):
        values = headers[chunk]
        start = values[0] * 4 + values[1] * 3 + values[2]
        values[0 if wide else 1] += count
        values[2] += (count + 1) // 2
        if values[0] * 4 + values[1] * 3 + values[2] > 65536:
            raise ValueError("TV registry child table exceeds its chunk")
        return start

    def visit(node):
        count = (node.descriptor & 0xffff) >> 1
        if len(node.children) != count:
            raise ValueError("Malformed TV registry child count")
        if not count:
            return
        key = node.chunk, id(node.children)
        if key in allocated:
            node.descriptor = allocated[key]
            return
        index = reserve(node.chunk, count, node.descriptor & 1)
        node.descriptor = index << 16 | (node.descriptor & 0xffff)
        allocated[key] = node.descriptor
        for child in node.children:
            visit(child)

    reserve(0, len(reg.roots), True)
    for root in reg.roots:
        visit(root)
    reg.headers = headers


def programme_order(stock, extra, order, reference):
    """Order the names only. A programme's FPS and audio binding stay with it."""
    if order == "append":
        return stock + extra
    if order == "bonus-first":
        return extra + stock
    if order != "ps3":
        raise ValueError("Unknown channel order")
    # Only the requested additions are available in the new game copy.
    selected = set(stock + extra)
    result = [s for s in reference if s in selected]
    if ([s for s in result if s in stock] != stock or
            [s for s in result if s in extra] != extra):
        raise ValueError("PS3 order does not preserve the selected programmes")
    return result


def expand_registry(data, programmes, *, order="append", ps3=None):
    reference = {}
    if order == "ps3":
        if ps3 is None:
            raise ValueError("PS3 order requires the PS3 registry")
        source = decode(ps3, *ENTRIES[0])
        reference = {name: surfaces(source, node) for name, node in channels(source)[1].items()}
    output = bytearray(data[:0x90])
    for entry, endian in ENTRIES:
        reg = decode(data, entry, endian)
        root, original = channels(reg)
        writer = ChannelWriter(reg)
        expected = {}
        for i, old in enumerate(root.children):
            key, name = reg.decode(old)
            extra = [p for p in programmes if p.channel == name]
            if not extra:
                continue
            stock = surfaces(reg, original[name])
            added = [p.surface for p in extra]
            if len(set(stock + added)) != len(stock) + len(added):
                raise ValueError(f"Duplicate TV programme on {name}")
            expected[name] = programme_order(stock, added, order, reference.get(name, []))
            children = [writer.copy(n) for n in old.children]
            children.extend(writer.node("SURFACE", p.surface, [writer.node("FPS", p.fps)])
                            for p in extra)
            # Keep LOGO and LABEL in their original slots. Move complete nodes,
            # including any authored FPS child and other per-show properties.
            positions = [j for j, node in enumerate(children) if reg.decode(node)[0] == "SURFACE"]
            shows = {reg.decode(children[j])[1]: children[j] for j in positions}
            for j, title in zip(positions, expected[name], strict=True):
                children[j] = shows[title]
            root.children[i] = writer.node(key, name, children)
        pack_arrays(reg)
        payload = reg.encode()
        struct.pack_into("<II", output, entry + 32, len(output), len(payload))
        output.extend(payload)
        check = decode(output, entry, endian)
        _, updated = channels(check)
        if any(surfaces(check, updated[k]) != v for k, v in expected.items()):
            raise ValueError("TV schedule did not round-trip in the requested order")
    return output


def bank_reads(path):
    """Return the six prefetched reads, without loading the streamed voices."""
    size = path.stat().st_size
    with path.open("rb") as bank:
        header = bank.read(48)
        if len(header) != 48:
            raise ValueError("Missing TV bank header")
        directory, = struct.unpack_from("<Q", header, 24)
        if directory < 48 or directory + 9 * 48 != size:
            raise ValueError("Invalid TV bank directory")
        bank.seek(directory)
        table = bank.read(9 * 48)
        if len(table) != 9 * 48 or table[96:104] != b"STRINGS\0":
            raise ValueError("Unknown TV bank layout")
        start, = struct.unpack_from("<I", table, 96 + 32)
        if start < 48 or not 0 < directory - start <= 1024 * 1024:
            raise ValueError("Invalid TV bank metadata size")
        bank.seek(start)
        metadata = bank.read(directory - start)
        if len(metadata) != directory - start:
            raise ValueError("Truncated TV bank metadata")
    first, last = (0, header), (directory, table)
    return size, [first, first, last, first, last, (start, metadata)]


def tv_archive(archive, original, registry, xbox_bank, expanded_bank):
    # Bypassing the cached Sv.xcr can leave unrelated RPG templates missing
    # on mission load. Keep both the loose files and all nine reads in sync.
    return replace_cached_reads(archive, {
        b"registry\\sv.xcr": (registry_reads(original), registry_reads(registry)),
        b"waves_xenon\\streamed_tv.xwc": (bank_reads(xbox_bank), bank_reads(expanded_bank)),
    }, level=6)


def ordinary(path):
    info = path.lstat()
    if stat.S_ISLNK(info.st_mode) or getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT:
        raise ValueError(f"Link or reparse point in TV input or destination: {path}")
    if not (stat.S_ISREG(info.st_mode) or stat.S_ISDIR(info.st_mode)):
        raise ValueError(f"Expected a regular file or directory: {path}")
    return info


def checked(path):
    for ancestor in reversed(path.parents):
        ordinary(ancestor)
    ordinary(path)
    return path


def verified(path, digest):
    if checked(path).stat().st_size > 4 * 1024 * 1024:
        raise ValueError(f"Unexpected file size: {path}")
    data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() != digest:
        raise ValueError(f"Unrecognized game data. Use an unmodified extracted copy: {path}")
    return data


def payload(folder):
    if stat.S_ISREG(ordinary(folder).st_mode):
        yield folder
    else:
        for child in sorted(folder.iterdir()):
            yield from payload(child)


def select(programmes, names):
    keys = {key for p in programmes for key in (p.wave, p.wave[6:])}
    wanted = {s.lower() for s in names}
    if wanted - keys:
        raise ValueError(f"Unknown programmes: {', '.join(sorted(wanted - keys))}. See --list.")
    return [p for p in programmes if not wanted or wanted.intersection((p.wave, p.wave[6:]))]


def new_file(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("xb") as file:
        file.write(data)


def build(args):
    xbox = checked(args.xbox.absolute())
    ps3 = checked(args.ps3.absolute())
    for subdir in ("PS3_GAME/USRDIR/CONTENT", "USRDIR/CONTENT", "CONTENT"):
        if (ps3 / subdir).is_dir():
            ps3 = checked(ps3 / subdir)
            break
    original = verified(xbox / REGISTRY, XBOX_SV)
    other = verified(ps3 / "REGISTRY/SV.XCR", PS3_SV)
    programmes = select(additions(original, other), args.program)
    if args.list:
        for p in programmes:
            print(f"{p.channel:10} {p.wave}")
        return
    if not args.output:
        raise ValueError("Provide a new output directory or use --list")
    out = Path(os.path.abspath(args.output))
    checked(out.parent)
    if out.exists() or any(out.is_relative_to(source.resolve()) for source in (xbox, ps3, args.ps3)):
        raise ValueError("Choose a new directory outside both games")
    if not args.audio_tool.is_file() or not args.video_tool.is_file():
        raise ValueError("Build the Rust tools and supply --audio-tool and --video-tool")
    if not (xbox / "System").is_dir() or not checked(xbox / "default.xex").is_file():
        raise ValueError("Missing System or default.xex in the Xbox dump")
    ps3_bank = checked(ps3 / "WAVES_PS3/STREAMED_TV.XWC")
    xbox_bank = checked(xbox / BANK)
    archive = verified(xbox / CACHE, XBOX_CACHE)
    registry = expand_registry(original, programmes, order=args.order, ps3=other)
    for p in programmes:
        # KO already has the complete retail Theora movie on the Xbox disc.
        if p.channel == "KO":
            checked(xbox / p.video)
        else:
            checked(ps3 / p.source)
            checked(xbox / VIDEOS / TEMPLATES[p.channel])
            if (xbox / p.video).exists():
                raise ValueError(f"Unexpected existing movie: {p.video}")
    # Only include original disc trees. Profiles, caches and executable
    # directories sometimes sit next to a dump and must stay private.
    files = []
    for item in xbox.iterdir():
        if item.name in ("Content", "System", "ExtraContent") or re.fullmatch("Content_[a-zA-Z]{3}", item.name):
            files.extend(p.relative_to(xbox) for p in payload(item))
    copy = [p for p in files if p not in (BANK, CACHE, REGISTRY)]
    if shutil.disk_usage(out.parent).free <= sum((xbox / p).stat().st_size for p in copy) + xbox_bank.stat().st_size:
        raise ValueError("Not enough space for the unmodified portion of the Xbox game")
    out.mkdir()
    game = out / "Darkness"
    audio = out / "audio"
    audio.mkdir()
    new_file(game / REGISTRY, registry)
    (game / BANK).parent.mkdir(parents=True, exist_ok=True)
    tool = args.audio_tool.absolute()
    subprocess.run([tool, "append-tv", xbox_bank, ps3_bank, game / BANK, *[p.wave for p in programmes]], check=True)
    new_file(game / CACHE, tv_archive(archive, original, registry, xbox_bank, game / BANK))
    for i, p in enumerate(programmes):
        print(f"[{i+1}/{len(programmes)}] {p.wave}", flush=True)
        subprocess.run([tool, "pack-tv-voice", game / BANK, ps3_bank, audio / (p.wave + ".drpcm"), p.wave],
                       check=True)
        if p.channel != "KO":
            (game / p.video).parent.mkdir(parents=True, exist_ok=True)
            subprocess.run([args.video_tool.absolute(), "convert-tv-extra", xbox / VIDEOS / TEMPLATES[p.channel],
                            ps3 / p.source, game / p.video, "--scale", str(args.scale)], check=True)
    print("Copying the unchanged game files to the private output...", flush=True)
    for name in copy + [Path("default.xex")]:
        destination = game / name
        destination.parent.mkdir(parents=True, exist_ok=True)
        with (xbox / name).open("rb") as src, destination.open("xb") as dst:
            shutil.copyfileobj(src, dst, 1024 * 1024)
    new_file(out / "tv-extras.json", (json.dumps([vars(p) for p in programmes], indent=2) + "\n").encode())
    print(subprocess.list2cmdline(["DarkRecomp.exe", "--game-dir", str(game),
                                   "--user-data-dir", str(out / "user-data"), "--audio-pack", str(audio)]))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("xbox", type=Path, help="original Xbox game directory containing default.xex")
    parser.add_argument("ps3", type=Path, help="extracted PS3 disc root or USRDIR/CONTENT directory")
    parser.add_argument("output", nargs="?", type=Path, help="new directory outside both sources")
    parser.add_argument("--list", action="store_true", help="show programme names without writing anything")
    parser.add_argument("--program", action="append", default=[], help="limit to this programme (repeatable)")
    parser.add_argument("--order", choices=("append", "bonus-first", "ps3"), default="append",
                        help="place additions after the originals (default), before them, or in PS3 broadcast order")
    parser.add_argument("--scale", type=int, choices=(1, 2), default=1)
    suffix = ".exe" if sys.platform == "win32" else ""
    for kind, folder, name in (("audio", "xwc_audio", "darkrecomp-xwc-audio"),
                               ("video", "video_mods", "darkrecomp-video-pack")):
        default = Path(__file__).parent / folder / "target/release" / (name + suffix)
        parser.add_argument(f"--{kind}-tool", type=Path, default=default)
    try:
        build(parser.parse_args())
    except (OSError, ValueError, subprocess.CalledProcessError, struct.error) as error:
        parser.exit(1, f"TV import failed: {error}\n")


if __name__ == "__main__":
    main()
