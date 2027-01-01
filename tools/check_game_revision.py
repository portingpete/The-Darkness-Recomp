"""Produce a shareable revision report without running or exporting game code."""
import argparse
import hashlib
import json
from pathlib import Path
import struct

from game_revisions import compatibility_sha256, load_catalog
from setup_linux import execution_info
from xex_image import decode_xex, MAX_IMAGE


def inspect_revision(data: bytes, catalog: Path) -> dict:
    expected, revisions = load_catalog(catalog)
    report = dict(size=len(data), xex_sha256=hashlib.sha256(data).hexdigest(),
                  approved=False, revision=None, execution_info=execution_info(data))
    try:
        header, image = decode_xex(data)
        report['image_sha256'] = hashlib.sha256(image).hexdigest()
        report['compatibility_sha256'] = compatibility_sha256(header, image)
    except (ValueError, RuntimeError, struct.error) as exc:
        report['error'] = str(exc)
        return report
    report['matches_aot_profile'] = report['compatibility_sha256'] == expected
    for revision in revisions:
        if all(report[k] == revision[k] for k in ('xex_sha256', 'image_sha256')):
            report['revision'] = revision['name']
            report['approved'] = report['matches_aot_profile']
            break
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('xex', type=Path, help='Path to your original default.xex')
    args = parser.parse_args()
    try:
        with args.xex.open('rb') as source:
            data = source.read(MAX_IMAGE + 1)
        if len(data) > MAX_IMAGE:
            parser.error('File exceeds the XEX size limit')
        report = inspect_revision(data, Path(__file__).resolve().parents[1] / 'config/game_revisions.toml')
    except (OSError, ValueError) as exc:
        parser.error(str(exc))
    print(json.dumps(report, indent=2))
    return 0 if report['approved'] else 1


if __name__ == '__main__':
    raise SystemExit(main())
