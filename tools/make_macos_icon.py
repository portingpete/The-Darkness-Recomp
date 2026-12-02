"""Package the existing PNG icon images as ICNS without resampling them."""
import argparse
from pathlib import Path
import struct


def convert(source: Path, output: Path) -> None:
    data = source.read_bytes()
    reserved, kind, count = struct.unpack_from('<HHH', data)
    if reserved or kind != 1 or len(data) < 6 + 16 * count:
        raise ValueError('Invalid ICO directory')
    types = {16: b'icp4', 32: b'icp5', 64: b'icp6', 128: b'ic07', 256: b'ic08'}
    images = {}
    for index in range(count):
        width, height, _, _, _, _, size, offset = struct.unpack_from('<BBBBHHII', data, 6 + 16 * index)
        width, height = width or 256, height or 256
        image = data[offset:offset + size]
        if width == height and width in types and len(image) == size and image.startswith(b'\x89PNG\r\n\x1a\n'):
            images[width] = types[width] + struct.pack('>I', len(image) + 8) + image
    if not images:
        raise ValueError('ICO has no supported PNG image entries')
    payload = b''.join(images[size] for size in sorted(images))
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_bytes(b'icns' + struct.pack('>I', len(payload) + 8) + payload)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    convert(args.source, args.output)
