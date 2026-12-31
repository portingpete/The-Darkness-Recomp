"""Build small copy/insert patches against files from the player's own dump."""
from hashlib import sha256
from pathlib import Path
import struct

MAGIC = b'DRMENU01'
LITERAL = 0xffffffff
HEADER = struct.Struct('<8sI64s')
RUN = struct.Struct('<II')


def header(target: bytes) -> bytes:
    if not 0 < len(target) <= 128 * 1024 * 1024:
        raise RuntimeError('Unsupported menu patch output size.')
    return HEADER.pack(MAGIC, len(target), sha256(target).hexdigest().encode('ascii'))


def menu_patch(original: bytes, target: bytes) -> bytes:
    # Index every eight-byte window, including unaligned strings. Prefer a
    # continuation when a short edit splits a longer sequence of copied bytes.
    width = 8
    index = {original[i:i + width]: i for i in range(len(original) - width + 1)}
    patch = bytearray(header(target))
    literal = pos = resume = inserted = 0
    while pos + width <= len(target):
        key = target[pos:pos + width]
        start = resume if original[resume:resume + width] == key else index.get(key)
        if start is None:
            pos += 1
            continue
        if literal < pos:
            inserted += pos - literal
            patch.extend(RUN.pack(LITERAL, pos - literal))
            patch.extend(target[literal:pos])
        size = width
        while (pos + size < len(target) and start + size < len(original)
               and original[start + size] == target[pos + size]):
            size += 1
        patch.extend(RUN.pack(start, size))
        resume = start + size
        pos += size
        literal = pos
    if literal < len(target):
        inserted += len(target) - literal
        patch.extend(RUN.pack(LITERAL, len(target) - literal))
        patch.extend(target[literal:])
    # Never fall back to including a whole menu if a wrong build was staged.
    if inserted > 128 * 1024 or len(patch) >= len(target) or len(patch) > 1024 * 1024:
        raise RuntimeError('Menu override does not match the menu source.')
    return bytes(patch)


def archive_patch(archive: bytes) -> bytes:
    # The same loose menu path used for localized copies. Keep all compressed
    # startup reads in the original archive on the player's machine.
    version, size = struct.unpack_from('<II', archive)
    strings = archive[8:8 + size].lower()
    old = b'gui\\cubewnd.xcr\0'
    new = b'gui\\pcmenu_.xcr\0'
    if (version != 0x101 or len(strings) != size or strings.count(old) != 1
            or new in strings or 8 + size >= len(archive)):
        raise RuntimeError('Unexpected startup archive menu entry.')
    at = strings.index(old)
    if at and strings[at - 1] != 0:
        raise RuntimeError('Ambiguous startup archive menu name.')
    start = 8 + at
    end = start + len(old)
    target = archive[:start] + new + archive[end:]
    return (header(target) + RUN.pack(0, start) + RUN.pack(LITERAL, len(new)) + new
            + RUN.pack(end, len(archive) - end))


def release_patches(root: Path, files: dict[str, Path]) -> dict[str, bytes]:
    prefix = 'build_native/Release/'
    menu = (root / 'Darkness/Content/Gui/CubeWnd.xcr').read_bytes()
    archive = (root / 'Darkness/Content/Xdf/GameContext_Create.XDF').read_bytes()
    metadata = prefix + 'CubeWnd.pc.xcr.source.sha256'
    hashes = (sha256(menu).hexdigest() + '\n' + sha256(archive).hexdigest() + '\n').encode('ascii')
    if files[metadata].read_bytes() != hashes:
        raise RuntimeError('Rebuild the native assets after changing the menu source.')
    patches = {metadata: MAGIC + b'\n' + hashes,
               prefix + 'GameContext_Create.pc.xdf': archive_patch(archive)}
    for name in ('CubeWnd.pc.xcr', 'CubeWnd.pc.ru.xcr'):
        path = prefix + name
        patches[path] = menu_patch(menu, files[path].read_bytes())
    return patches
