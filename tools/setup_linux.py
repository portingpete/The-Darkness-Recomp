#!/usr/bin/env python3
"""Copy a complete Windows release and owned game dump into a private Linux install.

Pinned UMU and GE-Proton archives come from their upstream GitHub releases.
Setup never runs the game, installs system packages, or changes a Wine prefix.
"""
from __future__ import annotations

import argparse
from contextlib import contextmanager
from dataclasses import dataclass
import hashlib
from http.client import HTTPException
import json
import os
from pathlib import Path, PurePosixPath
import re
import shlex
import shutil
import stat
import struct
import sys
import tarfile
import tempfile
from typing import BinaryIO, Iterator
import urllib.error
import urllib.request
import uuid


@dataclass(frozen=True)
class ToolSpec:
    name: str
    version: str
    url: str
    sha256: str
    root: str
    required: tuple[str, ...]
    archive_bytes: int | None = None
    asset_url: str | None = None


# GitHub release asset digests, sizes and IDs, verified December 29, 2026.
UMU = ToolSpec('umu', '1.4.4',
    'https://github.com/Open-Wine-Components/umu-launcher/releases/download/1.4.4/umu-launcher-1.4.4-zipapp.tar',
    'eb590691841f7fad3fc3ad8fd5db4ccb87849fe7948e62b28ece7a4ee48cc851',
    'umu', ('umu-run',), archive_bytes=430080,
    asset_url='https://api.github.com/repos/Open-Wine-Components/umu-launcher/releases/assets/488978464')
PROTON = ToolSpec('proton', 'GE-Proton11-7',
    'https://github.com/GloriousEggroll/proton-ge-custom/releases/download/GE-Proton11-7/GE-Proton11-7-x86_64.tar.gz',
    'c5448b76a230384e2d7bc6beb5ccb97bafb7e2c3b6c527cb03a1a546bbcb00a0',
    'GE-Proton11-7-x86_64', ('proton', 'files/bin/wine', 'files/bin/wineserver'), archive_bytes=563784602,
    asset_url='https://api.github.com/repos/GloriousEggroll/proton-ge-custom/releases/assets/566986538')
REQUIRED = ('DarkRecomp.exe', 'DarkRecompPreview.exe', 'DarkRecompSettings.exe',
    'avcodec-darkxma-62.dll', 'avutil-darkxma-60.dll', 'libwinpthread-1.dll',
    'CubeWnd.pc.xcr', 'CubeWnd.pc.ru.xcr', 'CubeWnd.pc.xcr.source.sha256', 'GameContext_Create.pc.xdf')
CRT = ('msvcp140.dll', 'vcruntime140.dll', 'vcruntime140_1.dll')
OPTIONAL_RELEASE_FILES = ('COPYING', 'README.md', 'STEAM_DECK.md', 'START_HERE.txt',
                          'CONTROLS.md', 'RENDERING.md', 'tools/add_steam_shortcut.py')
MANIFEST = 'LINUX_SETUP.json'
UPDATE_MARKER = '.darkrecomp-update'
UPDATE_MESSAGE = b'DarkRecomp Linux setup in progress. Rerun setup to finish.\n'
VERSION = 1
MAX_XEX_HEADER = 0x100000


class SetupError(RuntimeError):
    pass


def stream_digest(stream: BinaryIO, output: BinaryIO | None = None) -> str:
    digest = hashlib.sha256()
    for chunk in iter(lambda: stream.read(1024 * 1024), b''):
        digest.update(chunk)
        if output is not None and output.write(chunk) != len(chunk):
            raise OSError('Incomplete write during Linux setup.')
    return digest.hexdigest()


def hash_file(path: Path) -> str:
    with path.open('rb') as stream:
        return stream_digest(stream)


def absolute(path: Path, label: str) -> Path:
    if not path.is_absolute():
        raise SetupError(f'{label} must be an absolute Linux path: {path}')
    return path.resolve()


def under(path: Path, parent: Path) -> bool:
    return path == parent or parent in path.parents


def no_links(path: Path) -> None:
    for part in (*reversed(path.parents), path):
        if part.is_symlink():
            raise SetupError(f'Refusing a destination symlink: {part}')


def windows_mount(path: Path) -> bool:
    return re.match(r'^/mnt/[a-z](?:/|$)', str(path), re.IGNORECASE) is not None


def default_install(source: Path) -> Path:
    # Match SetupLinux.cmd when a sibling would end up on a Windows drive.
    if windows_mount(source) or windows_mount(source.resolve()):
        return Path.home() / '.local/share/darkrecomp'
    return source.with_name(source.name + '-linux')


def validate_install(install: Path, source: Path, game: Path) -> None:
    if windows_mount(install):
        raise SetupError('Install on the Linux filesystem, not a Windows /mnt/<drive> folder. '
                         'Choose a folder in your Linux home directory or on an ext4-formatted drive.')
    if install == Path('/') or install == Path.home():
        raise SetupError('Choose a private installation subdirectory.')
    for origin in (source, game):
        if under(install, origin) or under(origin, install):
            raise SetupError(f'Source and installation must not overlap: {origin}, {install}')
    no_links(install)
    parent = install
    while not parent.exists():
        parent = parent.parent
    if not parent.is_dir():
        raise SetupError(f'Installation parent is not a directory: {parent}')
    info = parent.stat()
    if hasattr(os, 'geteuid') and (info.st_uid != os.geteuid() or info.st_mode & 0o022):
        raise SetupError(f'Installation parent must belong to you and not be writable by others: {parent}')
    # Reject Windows-backed mount types even if mounted at an unusual location.
    mountinfo = Path('/proc/self/mountinfo')
    if mountinfo.exists():
        matches = []
        for line in mountinfo.read_text().splitlines():
            before, separator, after = line.partition(' - ')
            if not separator:
                continue
            fields = before.split()
            mount = Path(fields[4].replace('\\040', ' ').replace('\\134', '\\'))
            if under(parent, mount):
                matches.append((len(str(mount)), after.split()[0]))
        if matches and max(matches)[1] in ('9p', 'drvfs', 'ntfs', 'ntfs3', 'fuseblk'):
            raise SetupError('The installation must use the Linux filesystem, not a Windows-backed mount. '
                             'Choose a folder in your Linux home directory or on an ext4-formatted drive.')


def names_in(directory: Path) -> dict[str, Path]:
    if not directory.is_dir():
        raise SetupError(f'Missing directory: {directory}')
    result = {}
    for path in directory.iterdir():
        folded = path.name.casefold()
        if folded in result:
            raise SetupError(f'Ambiguous Windows filename casing in {directory}: {path.name}')
        result[folded] = path
    return result


def required_file(directory: Path, name: str) -> Path:
    path = names_in(directory).get(name.casefold())
    if path is None or path.is_symlink() or not path.is_file() or not path.stat().st_size:
        raise SetupError(f'Missing, empty, or linked required file: {directory / name}')
    return path


def fail_game_walk(error: OSError) -> None:
    raise SetupError(f'Cannot read original game directory: {error}') from error


def is_wsl2() -> bool:
    release = Path('/proc/sys/kernel/osrelease')
    text = release.read_text().lower() if release.exists() else ''
    return 'microsoft' in text and ('wsl2' in text or Path('/dev/dxg').exists())


def release_resources(source: Path) -> dict[Path, tuple[Path, bool]]:
    """Retain release instructions and licenses without copying unrelated tools."""
    result = {}

    def inspect(path: Path, directory: bool = False) -> bool:
        try:
            mode = path.lstat().st_mode
        except FileNotFoundError:
            return False
        expected = stat.S_ISDIR if directory else stat.S_ISREG
        if not expected(mode):
            raise SetupError(f'Release resources must be real files/directories, not links: {path}')
        return True

    for name in OPTIONAL_RELEASE_FILES:
        relative = Path(name)
        parent = source
        for part in relative.parts[:-1]:
            parent /= part
            if not inspect(parent, directory=True):
                break
        else:
            path = source / relative
            if inspect(path):
                result[Path('game') / relative] = (path, False)

    def fail_walk(error: OSError) -> None:
        raise SetupError(f'Cannot read release resources: {error}') from error

    third_party = source / 'ThirdParty'
    if inspect(third_party, directory=True):
        for current, directories, files in os.walk(third_party, followlinks=False, onerror=fail_walk):
            directory = Path(current)
            for name in directories:
                if not inspect(directory / name, directory=True):
                    raise SetupError(f'Release resource directory disappeared: {directory / name}')
            for name in files:
                path = directory / name
                if not inspect(path):
                    raise SetupError(f'Release resource file disappeared: {path}')
                result[Path('game') / path.relative_to(source)] = (path, False)
    return result


def unique_manifest_entries(pairs):
    result = {}
    for name, value in pairs:
        if name in result:
            raise ValueError(f'Duplicate manifest entry: {name}')
        result[name] = value
    return result


def read_install_manifest(path: Path) -> dict:
    no_links(path)
    try:
        info = path.lstat()
    except FileNotFoundError:
        return {}
    if not stat.S_ISREG(info.st_mode):
        raise SetupError('The setup manifest must be an ordinary file. Preserve this install.')
    try:
        old = json.loads(path.read_bytes(), object_pairs_hook=unique_manifest_entries)
    except (ValueError, RecursionError) as error:
        raise SetupError('Cannot read the setup manifest. Preserve this install.') from error
    if not isinstance(old, dict) or not isinstance(old.get('files'), dict) or not isinstance(old.get('tools'), dict):
        raise SetupError('Existing setup manifest is invalid; preserve this install.')
    if old.get('setup_version') != VERSION:
        raise SetupError('Existing setup manifest has an unsupported version; preserve this install.')
    for spec in (UMU, PROTON):
        record = old['tools'].get(spec.name, {})
        if not isinstance(record, dict) or not isinstance(record.get('files', {}), dict):
            raise SetupError(f'Invalid {spec.name} record in setup manifest. Preserve this install.')
    return old


def read_release_manifest(source: Path) -> dict:
    path = source / 'RELEASE.json'
    try:
        info = path.lstat()
    except FileNotFoundError:
        return {}
    if not stat.S_ISREG(info.st_mode) or info.st_size > 4 * 1024 * 1024:
        raise SetupError('RELEASE.json must be an ordinary release manifest.')

    try:
        manifest = json.loads(path.read_bytes(), object_pairs_hook=unique_manifest_entries)
    except (ValueError, RecursionError) as error:
        raise SetupError('Cannot read RELEASE.json. Extract the complete release again.') from error
    if not isinstance(manifest, dict):
        raise SetupError('Invalid RELEASE.json.')
    return manifest


def verify_release_files(source: Path, manifest: dict,
                         files: dict[Path, tuple[Path, bool]]) -> dict[Path, str]:
    if 'sha256' not in manifest:
        return {}
    entries = manifest['sha256']
    if not isinstance(entries, dict):
        raise SetupError('Invalid file hash manifest in RELEASE.json.')
    expected = {}
    for name, digest in entries.items():
        key = name.casefold()
        if key in expected or not isinstance(digest, str) or not re.fullmatch(r'[0-9a-fA-F]{64}', digest):
            raise SetupError(f'Invalid or ambiguous file hash manifest entry in RELEASE.json: {name}')
        expected[key] = digest.lower()

    hashes = {}
    binaries = Path('build_native/Release')
    required = {'launch.sh'}
    required.update((binaries / name).as_posix().casefold() for name in (*REQUIRED, *CRT))
    available_binaries = set()
    for destination, (origin, immutable) in files.items():
        if destination.parent == Path('game') / binaries:
            available_binaries.add(destination.name.casefold())
            # Explicit CRT fallback files belong to the caller's redist, not the ZIP.
            if origin.parent != source / binaries:
                continue
        if immutable:
            continue
        name = origin.relative_to(source).as_posix()
        key = name.casefold()
        if key not in expected:
            if key in required:
                raise SetupError(f'File hash manifest in RELEASE.json is missing {name}.')
            continue
        digest = hash_file(origin)
        if digest != expected[key]:
            raise SetupError(f'Release file SHA256 mismatch: {name}. Extract the complete release again.')
        hashes[origin] = digest
    for key in expected:
        parent, _, name = key.rpartition('/')
        if parent == binaries.as_posix().casefold() and name.endswith('.dll') and name not in available_binaries:
            raise SetupError(f'Missing DLL listed in RELEASE.json: {key}. Extract the complete release again.')
    return hashes


def execution_info(data: bytes) -> dict[str, str] | None:
    """Read the optional XEX2 identifiers for diagnostics, independent of approval."""
    if len(data) < 24 or data[:4] != b'XEX2':
        return None
    size, count = struct.unpack_from('>I8xI', data, 8)
    end = 24 + count * 8
    if not end <= size <= min(len(data), MAX_XEX_HEADER):
        return None
    info = None
    for pos in range(24, end, 8):
        key, address = struct.unpack_from('>II', data, pos)
        if key == 0x40006:
            if info is not None or not end <= address <= size - 24:
                return None
            info = address
    if info is None:
        return None
    media, version, base, title = struct.unpack_from('>IIII', data, info)
    return dict(title_id=f'{title:08X}', media_id=f'{media:08X}',
                version=f'{version:08X}', base_version=f'{base:08X}')


def rejected_xex_description(xex: Path, original: os.stat_result) -> str:
    def identity(info: os.stat_result) -> tuple[int, ...]:
        # On Windows stat and fstat can disagree about the meaning of ctime.
        stamp = info.st_dev, info.st_ino, info.st_size, info.st_mtime_ns
        return stamp if os.name == 'nt' else (*stamp, info.st_ctime_ns)

    expected = identity(original)
    try:
        with xex.open('rb') as source:
            if identity(os.fstat(source.fileno())) != expected:
                return ''
            info = execution_info(source.read(MAX_XEX_HEADER))
            if identity(os.fstat(source.fileno())) != expected or identity(xex.stat()) != expected:
                return ''
    except OSError:
        # Keep the unsupported-hash error if the optional header cannot be read.
        return ''
    if info is None:
        return ''
    return (f"XEX header: title ID {info['title_id']}, media ID {info['media_id']}, "
            f"version {info['version']}, base version {info['base_version']}\n")


def check_game_revision(manifest: dict, xex: Path) -> str | None:
    """Reject mismatched dumps before copying gigabytes or acquiring Proton.

    Older releases and build trees have no list. The game always verifies both
    the original file and the decoded image itself, regardless of this check.
    """
    if 'game_xex_sha256' not in manifest:
        return None
    hashes = manifest['game_xex_sha256']
    if (not isinstance(hashes, list) or not 1 <= len(hashes) <= 256 or
            not all(isinstance(value, str) and re.fullmatch('[0-9a-f]{64}', value) for value in hashes)):
        raise SetupError('Invalid default.xex revision list in RELEASE.json.')
    original = xex.stat()
    size = original.st_size
    if size > 64 * 1024 * 1024:
        raise SetupError('Selected default.xex exceeds the 64 MiB runtime limit.')
    digest = hash_file(xex)
    if digest not in hashes:
        raise SetupError(
            f'This release does not support this default.xex revision ({size} bytes).\n'
            f'Received SHA256: {digest}\n' +
            rejected_xex_description(xex, original) +
            'Supported SHA256:\n' + '\n'.join(hashes) +
            '\nA different revision can be a valid dump. Use a matching original disc dump. '
            'Include this diagnostic and your disc or download edition in the report. Keep game files private.')
    return digest


def source_files(
    source: Path, game: Path, crt: Path | None, wsl: bool,
) -> tuple[dict[Path, tuple[Path, bool]], dict[Path, str]]:
    """Collect destination files with their immutability and already verified source hashes."""
    result = {Path('game/Launch.sh'): (required_file(source, 'Launch.sh'), False)}
    result.update(release_resources(source))
    release = source / 'build_native/Release'
    for name in REQUIRED:
        path = required_file(release, name)
        result[Path('game/build_native/Release') / path.name] = (path, False)
    for name in CRT:
        available = names_in(release).get(name.casefold())
        path = required_file(release, name) if available else required_file(crt or release, name)
        result[Path('game/build_native/Release') / path.name] = (path, False)
    # Include the full DLL set from the release and, when supplied, the x64 CRT.
    for directory in (release, crt):
        if directory:
            for path in directory.iterdir():
                if path.suffix.casefold() == '.dll':
                    if path.is_symlink() or not path.is_file() or not path.stat().st_size:
                        raise SetupError(f'Invalid release DLL: {path}')
                    key = Path('game/build_native/Release') / path.name
                    previous = next((key2 for key2 in result if str(key2).casefold() == str(key).casefold()), None)
                    if previous is None:
                        result[key] = (path, False)
    if wsl:
        result[Path('wsl_graphics.py')] = (required_file(source / 'tools', 'wsl_graphics.py'), False)
    manifest = read_release_manifest(source)
    xex = required_file(game, 'default.xex')
    xex_digest = check_game_revision(manifest, xex)
    source_hashes = verify_release_files(source, manifest, result)
    if xex_digest is not None:
        source_hashes[xex] = xex_digest
    result[Path('game/Darkness/default.xex')] = (xex, True)
    roots = names_in(game)
    for name in ('Content', 'System'):
        item = roots.get(name.casefold())
        if item is None or item.is_symlink() or not item.is_dir():
            raise SetupError(f'Missing original game directory: {game / name}')
    for current, dirs, files in os.walk(game, followlinks=False, onerror=fail_game_walk):
        directory = Path(current)
        names = set()
        for name in dirs + files:
            folded = name.casefold()
            if folded in names:
                raise SetupError(f'Ambiguous Windows filename casing in {directory}: {name}')
            names.add(folded)
        for name in dirs:
            if (directory / name).is_symlink():
                raise SetupError(f'Game folders must be real directories: {directory / name}')
        for name in files:
            path = directory / name
            if path.is_symlink() or not path.is_file():
                raise SetupError(f'Game files must be real files: {path}')
            relative = path.relative_to(game)
            parts = list(relative.parts)
            if len(parts) == 1 and parts[0].casefold() == 'default.xex':
                continue
            if parts[0].casefold() in ('content', 'system'):
                parts[0] = {'content': 'Content', 'system': 'System'}[parts[0].casefold()]
            result[Path('game/Darkness').joinpath(*parts)] = (path, True)
    return result, source_hashes


def archive_members(bundle: tarfile.TarFile, root: str, staging: Path) -> dict[tuple[str, ...], tarfile.TarInfo]:
    members = {}
    for item in bundle.getmembers():
        parts = PurePosixPath(item.name).parts
        if (not parts or parts[0] != root or '..' in parts or item.name.startswith('/') or
                '\\' in item.name or '\0' in item.name or parts in members):
            raise SetupError(f'Unsafe or duplicate archive path: {item.name}')
        if not (item.isfile() or item.isdir() or item.issym()) or item.islnk() or item.sparse:
            raise SetupError(f'Unsupported archive entry: {item.name}')
        if hasattr(tarfile, 'data_filter'):
            try:
                tarfile.data_filter(item, str(staging))
            except tarfile.TarError as error:
                raise SetupError(f'Unsafe archive entry: {item.name}: {error}') from error
        members[parts] = item
    if (root,) in members and not members[(root,)].isdir():
        raise SetupError(f'Archive root must be a directory: {root}')
    for parts in members:
        for length in range(1, len(parts)):
            ancestor = members.get(parts[:length])
            if ancestor and not ancestor.isdir():
                raise SetupError(f'Archive writes through a non-directory ancestor: {"/".join(parts)}')
    # Resolve link components before '..', including other archive symlinks.
    def resolve_link(start: tuple[str, ...], target: str, visiting: set[tuple[str, ...]]) -> tuple[str, ...]:
        if not target or target.startswith('/') or '\\' in target or '\0' in target:
            raise SetupError(f'Unsafe archive symlink target: {target}')
        resolved = list(start)
        for component in target.split('/'):
            if component in ('', '.'):
                continue
            if component == '..':
                if len(resolved) <= 1:
                    raise SetupError(f'Archive symlink escapes its root: {target}')
                resolved.pop()
                continue
            resolved.append(component)
            key = tuple(resolved)
            linked = members.get(key)
            if linked and linked.issym():
                if key in visiting or len(visiting) >= 40:
                    raise SetupError(f'Cyclic archive symlink: {"/".join(key)}')
                resolved = list(resolve_link(key[:-1], linked.linkname, visiting | {key}))
        return tuple(resolved)
    for parts, item in members.items():
        if item.issym():
            resolve_link(parts[:-1], item.linkname, {parts})
    return members


def extract_archive(archive: Path, staging: Path, root: str) -> Path:
    """Extract only validated directories/files, then contained relative links.

    Fresh private staging plus exclusive file creation avoids following archive
    links. No extractall, metadata ownership restoration, or recursive deletion.
    """
    if staging.exists() or staging.is_symlink():
        raise SetupError(f'Archive staging directory already exists: {staging}')
    no_links(staging.parent)
    with tarfile.open(archive, 'r:*') as bundle:
        members = archive_members(bundle, root, staging)
        staging.mkdir(mode=0o700)
        for parts, item in sorted(members.items(), key=lambda pair: len(pair[0])):
            destination = staging.joinpath(*parts)
            destination.parent.mkdir(parents=True, exist_ok=True)
            if item.isdir():
                destination.mkdir(exist_ok=True)
            elif item.isfile():
                with bundle.extractfile(item) as original, destination.open('xb') as copied:
                    shutil.copyfileobj(original, copied, 1024 * 1024)
                destination.chmod(item.mode & 0o777)
        for parts, item in members.items():
            if item.issym():
                destination = staging.joinpath(*parts)
                destination.parent.mkdir(parents=True, exist_ok=True)
                destination.symlink_to(item.linkname)
    return staging / root


class DownloadError(SetupError):
    """A failed transfer can retry. Local file errors must propagate."""


def download_attempt(spec: ToolSpec, url: str, archive: Path) -> None:
    request = urllib.request.Request(url, headers={
        'User-Agent': 'DarkRecomp-Linux-Setup/1', 'Accept': 'application/octet-stream',
        'Accept-Encoding': 'identity', 'Cache-Control': 'no-cache',
    })
    try:
        response = urllib.request.urlopen(request, timeout=60)
    except urllib.error.HTTPError as error:
        error.close()
        raise DownloadError(f'HTTP {error.code}') from None
    except (OSError, HTTPException) as error:
        # Redirects can contain signed URLs. Keep them out of setup logs.
        raise DownloadError(f'connection failed ({type(error).__name__})') from None

    with response:
        status = getattr(response, 'status', 200)
        if status != 200:
            raise DownloadError(f'HTTP {status}, expected a complete download')
        expected = spec.archive_bytes
        length = getattr(response, 'headers', {}).get('Content-Length')
        if expected is not None and length is not None and length != str(expected):
            raise DownloadError(f'unexpected Content-Length, expected {expected} bytes')

        with atomic_output(archive, 0o600, replace=False) as copied:
            digest = hashlib.sha256()
            received = 0
            while True:
                try:
                    chunk = response.read(1024 * 1024)
                except (OSError, HTTPException) as error:
                    raise DownloadError(f'transfer stopped after {received} bytes ({type(error).__name__})') from None
                if not chunk:
                    break
                received += len(chunk)
                if expected is not None and received > expected:
                    raise DownloadError(f'download exceeds {expected} bytes')
                if copied.write(chunk) != len(chunk):
                    raise OSError('Incomplete write during Linux setup.')
                digest.update(chunk)
            if expected is not None and received != expected:
                raise DownloadError(f'received {received} of {expected} bytes')
            if digest.hexdigest() != spec.sha256:
                raise DownloadError(f'SHA256 mismatch after {received} bytes '
                                    f'(got {digest.hexdigest()}, expected {spec.sha256})')


def download_archive(spec: ToolSpec, archive: Path) -> None:
    print(f'Downloading {spec.name} {spec.version} from {spec.url}', flush=True)
    # The asset API gives us a fresh request for the same pinned GitHub release.
    urls = [spec.url, spec.asset_url] if spec.asset_url else [spec.url]
    for attempt, url in enumerate(urls):
        try:
            download_attempt(spec, url, archive)
            return
        except DownloadError as error:
            if attempt == 0 and spec.asset_url:
                print(f'{spec.name} download failed ({error}). Retrying once via the GitHub release asset API.', flush=True)
                continue
            raise SetupError(f'{spec.name} download failed ({error}). '
                             f'Download {spec.url} separately and pass --{spec.name}-archive FILE.') from None


def get_archive(spec: ToolSpec, supplied: Path | None, install: Path, skip_download: bool, *,
                local_repair: bool = False) -> Path:
    archive = supplied or install / 'downloads' / spec.url.rsplit('/', 1)[-1]
    if archive.is_symlink():
        raise SetupError(f'Archive must be a regular file: {archive}')
    if supplied and (archive.is_symlink() or not archive.is_file()):
        raise SetupError(f'Missing regular offline archive: {archive}')
    if not archive.exists():
        if local_repair:
            raise SetupError(f'{spec.name} runner repair requires its pinned archive. Supply it with --umu-archive.')
        if skip_download:
            raise SetupError(f'{spec.name} archive missing; supply its pinned archive or omit --skip-download.')
        archive.parent.mkdir(parents=True, exist_ok=True)
        no_links(archive.parent)
        download_archive(spec, archive)
    if hash_file(archive) != spec.sha256:
        raise SetupError(f'{spec.name} archive SHA256 differs from the pinned official release: {archive}')
    return archive


def installed_tool(spec: ToolSpec, install: Path, manifest: dict) -> bool:
    record = manifest.get('tools', {}).get(spec.name, {})
    if record.get('archive_sha256') != spec.sha256 or record.get('version') != spec.version:
        return False
    root = install / spec.root
    if root.is_symlink():
        return False
    for relative in spec.required:
        path = root / relative
        if not path.is_file() or not os.access(path, os.X_OK) or not under(path.resolve(), root.resolve()):
            return False
        if hash_file(path) != record.get('files', {}).get(relative):
            return False
    return True


def install_tool(spec: ToolSpec, archive: Path, install: Path) -> dict:
    destination = install / spec.root
    if destination.exists() or destination.is_symlink():
        raise SetupError(f'Existing {spec.name} installation differs or is unmanaged; preserve it and choose another install directory: {destination}')
    staging = install / ('.extract-' + spec.name + '-' + uuid.uuid4().hex)
    extracted = extract_archive(archive, staging, spec.root)
    for relative in spec.required:
        path = extracted / relative
        if not path.is_file() or not under(path.resolve(), extracted.resolve()):
            raise SetupError(f'Pinned {spec.name} archive is missing {relative}')
        path.chmod(path.stat().st_mode | 0o111)
    extracted.rename(destination)
    staging.rmdir()
    return {'version': spec.version, 'archive_sha256': spec.sha256, 'url': spec.url,
            'files': {relative: hash_file(destination / relative) for relative in spec.required}}


def missing_managed_umu(install: Path, manifest: dict) -> str | None:
    record = manifest.get('tools', {}).get(UMU.name)
    runner = install / UMU.root / 'umu-run'
    if (runner.exists() or runner.is_symlink() or not isinstance(record, dict) or
            record.get('archive_sha256') != UMU.sha256 or record.get('version') != UMU.version):
        return None
    files = record.get('files')
    digest = files.get('umu-run') if isinstance(files, dict) else None
    return digest if isinstance(digest, str) and re.fullmatch(r'[0-9a-f]{64}', digest) else None


def adopt_tool(spec: ToolSpec, archive: Path, install: Path, *, missing_runner: str | None = None) -> dict:
    """Verify the tree and optionally restore one positively identified absent runner."""
    destination = install / spec.root
    no_links(destination)
    if not destination.is_dir():
        raise SetupError(f'Existing tool is not a directory: {destination}')
    print(f'Verifying existing {spec.name} against its pinned archive...', flush=True)
    recovery_path = destination / 'umu-run' if missing_runner is not None else None
    recovery_member = None
    with tarfile.open(archive, 'r:*') as bundle:
        members = archive_members(bundle, spec.root, install / '.validation-unused')
        for parts, item in members.items():
            path = install.joinpath(*parts)
            if item.issym():
                if not path.is_symlink() or os.readlink(path) != item.linkname:
                    raise SetupError(f'Existing tool link differs from pinned archive: {path}')
            elif item.isdir():
                no_links(path)
                if path.is_symlink() or not path.is_dir():
                    raise SetupError(f'Existing tool directory differs from pinned archive: {path}')
            else:
                no_links(path)
                if path == recovery_path and not path.exists():
                    recovery_member = item
                    continue
                if path.is_symlink() or not path.is_file() or path.stat().st_size != item.size:
                    raise SetupError(f'Existing tool file differs from pinned archive: {path}')
                digest = hashlib.sha256()
                with bundle.extractfile(item) as original:
                    for chunk in iter(lambda: original.read(1024 * 1024), b''):
                        digest.update(chunk)
                if hash_file(path) != digest.hexdigest():
                    raise SetupError(f'Existing tool bytes differ from pinned archive: {path}')
        if recovery_path is not None:
            if recovery_member is None:
                raise SetupError(f'Pinned UMU runner was not found as a missing ordinary file: {recovery_path}')
            mode = (recovery_member.mode & 0o777) | 0o111
            try:
                with bundle.extractfile(recovery_member) as original, atomic_output(
                        recovery_path, mode, replace=False) as output:
                    if stream_digest(original, output) != missing_runner:
                        raise SetupError('Pinned UMU runner bytes differ from the installation receipt.')
            except FileExistsError as error:
                raise SetupError(f'UMU runner appeared during repair; preserving it: {recovery_path}') from error
    for relative in spec.required:
        if not os.access(destination / relative, os.X_OK):
            raise SetupError(f'Existing tool lacks executable permissions: {destination / relative}')
    return {'version': spec.version, 'archive_sha256': spec.sha256, 'url': spec.url,
            'files': {relative: hash_file(destination / relative) for relative in spec.required}}


def launcher_text(install: Path, wsl: bool, profile: str | None = None) -> str:
    restore_profile = ''
    if profile:
        # A desktop shortcut has no launcher environment. Keep the standard
        # managed layout relocatable, and shell-quote an external profile.
        value = '"${root%/*}"' if profile == '..' else shlex.quote(profile)
        restore_profile = 'if [[ -z ${RECOMPLAUNCHER_DATA:-} ]]; then export RECOMPLAUNCHER_DATA=' + value + '; fi\n'
    text = f'''#!/usr/bin/env bash
set -euo pipefail
root=$(cd -- "$(dirname -- "${{BASH_SOURCE[0]}}")" && pwd -P)
# Share the install directory lock with setup when flock is available.
# The marker also survives an interrupted writer and covers minimal runtimes.
if command -v flock >/dev/null 2>&1; then
    exec {{install_fd}}<"$root"
    flock -sn "$install_fd" || {{ echo 'Linux setup is running. Try again when it finishes.' >&2; exit 1; }}
fi
if [[ -e "$root/{UPDATE_MARKER}" || -L "$root/{UPDATE_MARKER}" ]]; then
    echo 'Linux installation incomplete. Rerun setup with the same source before playing.' >&2
    exit 1
fi
if [[ -L "$root/game" || -L "$root/game/Launch.sh" || ! -f "$root/game/Launch.sh" || ! -s "$root/game/Launch.sh" ||
      ! -x "$root/game/Launch.sh" ]]; then
    echo 'Linux installation incomplete. Rerun setup to restore game/Launch.sh.' >&2
    exit 1
fi
{restore_profile}check_runtime_dir() {{
    if [[ -L $1 || ( -e $1 && ! -d $1 ) ]]; then
        printf 'Expected an ordinary runtime directory: %s\\n' "$1" >&2
        exit 1
    fi
}}
[[ -n ${{WINEPREFIX:-}} ]] || check_runtime_dir "$root/ge-prefix"
[[ -n ${{DARKRECOMP_RUNTIME_DATA:-}} ]] || check_runtime_dir "$root/linux-data"
[[ -n ${{DARKRECOMP_RUNTIME_CACHE:-}} ]] || check_runtime_dir "$root/linux-cache"
if [[ -z ${{UMU_FOLDERS_PATH:-}} && -z ${{DARKRECOMP_RUNTIME_DATA:-}} ]]; then
    check_runtime_dir "$root/linux-data/umu"
fi
export DARKRECOMP_RUNTIME_DATA="${{DARKRECOMP_RUNTIME_DATA:-$root/linux-data}}"
export DARKRECOMP_RUNTIME_CACHE="${{DARKRECOMP_RUNTIME_CACHE:-$root/linux-cache}}"
export XDG_DATA_HOME="$DARKRECOMP_RUNTIME_DATA"
export XDG_CACHE_HOME="$DARKRECOMP_RUNTIME_CACHE"
export UMU_FOLDERS_PATH="${{UMU_FOLDERS_PATH:-$XDG_DATA_HOME}}"
export WINEPREFIX="${{WINEPREFIX:-$root/ge-prefix}}"
# Distinguish the installed game from an unpacked release. Only a matching
# game/Launch.sh knows how to request the installed profile from its EXE.
export DARKRECOMP_INSTALLED_GAME="$root/game"
export GAMEID="${{GAMEID:-umu-default}}"
export PROTONPATH="${{PROTONPATH:-$root/{PROTON.root}}}"
mode=play
case "${{1:-}}" in
    play|mute|check) mode=$1; shift ;;
    help|--help|-h) exec "$root/game/Launch.sh" help ;;
esac
'''
    text += '''# The payload may have an older Launch.sh. Select UMU before handing off.
check_runtime_dir "$root/umu"
local_runner="$root/umu/umu-run"
if [[ -f $local_runner && -s $local_runner && -x $local_runner ]]; then
    export PATH="$root/umu:$PATH"
else
    manifest="$root/LINUX_SETUP.json"
    # Check before prepending the tool directory. Keep legacy PATH fallback
    # available when the caller's restricted PATH omits a host Python.
    if [[ -f /usr/bin/python3 && -x /usr/bin/python3 ]]; then
        python=/usr/bin/python3
    elif [[ -f /bin/python3 && -x /bin/python3 ]]; then
        python=/bin/python3
    else
        python=$(type -P python3) || python=''
    fi
    if [[ -z $python || -L $manifest || ! -f $manifest ]] ||
            ! "$python" -I -S - "$manifest" <<'PY_UMU'
import json
import sys

def unique_entries(pairs):
    result = {}
    for name, value in pairs:
        if name in result:
            raise ValueError("duplicate installation receipt key")
        result[name] = value
    return result

try:
    with open(sys.argv[1], "rb") as stream:
        data = stream.read(8 * 1024 * 1024 + 1)
    if len(data) > 8 * 1024 * 1024:
        raise ValueError("installation receipt too large")
    receipt = json.loads(data, object_pairs_hook=unique_entries)
    tools = receipt.get("tools", {})
    external_tools = (isinstance(receipt.get("files"), dict) and isinstance(tools, dict)
                      and not any(key.casefold() == "umu" for key in tools))
except (OSError, ValueError, AttributeError, RecursionError):
    external_tools = False
raise SystemExit(0 if external_tools else 1)
PY_UMU
    then
        printf 'Pinned UMU runner unavailable at %s. Rerun setup with the verified UMU archive.\\n' "$local_runner" >&2
        exit 1
    fi
fi
'''
    if wsl:
        text += '''# Tested WSL defaults; later --width/--height/--fps arguments override them.
export DARKRECOMP_RUNTIME_PARENT="$root/wsl-pv"
export DARKRECOMP_SETUP_LOG_DIR="$root/evidence"
runtime_root="$UMU_FOLDERS_PATH/umu/steamrt4"
export DARKRECOMP_REAL_BWRAP="${DARKRECOMP_REAL_BWRAP:-$runtime_root/pressure-vessel/libexec/steam-runtime-tools-0/srt-bwrap}"
DARKRECOMP_REAL_BWRAP=$(python3 -c 'import pathlib,sys; root=pathlib.Path(sys.argv[1]).resolve(); path=pathlib.Path(sys.argv[2]).resolve(); assert path==root or root in path.parents, "bwrap must remain in the UMU runtime"; print(path)' "$runtime_root" "$DARKRECOMP_REAL_BWRAP")
export DARKRECOMP_REAL_BWRAP
export PRESSURE_VESSEL_BWRAP="$root/wsl_graphics.py"
export PRESSURE_VESSEL_VARIABLE_DIR="$root/wsl-pv"
export PRESSURE_VESSEL_GC_RUNTIMES=0
export GALLIUM_DRIVER="${GALLIUM_DRIVER:-d3d12}"
export LD_LIBRARY_PATH="/usr/lib/wsl/lib:${LD_LIBRARY_PATH-}"
export PROTON_USE_WINED3D="${PROTON_USE_WINED3D:-1}"
if [[ $mode != check ]]; then
    exec "$root/game/Launch.sh" "$mode" --width 640 --height 360 --fps 30 "$@"
fi
'''
    return text + 'exec "$root/game/Launch.sh" "$mode" "$@"\n'


@contextmanager
def atomic_output(destination: Path, mode: int, *, replace: bool = True) -> Iterator[BinaryIO]:
    """Commit a complete file or discard only this attempt's temporary copy."""
    no_links(destination)
    destination.parent.mkdir(parents=True, exist_ok=True)
    output = tempfile.NamedTemporaryFile(prefix='.' + destination.name + '-', dir=destination.parent, delete=False)
    temporary = Path(output.name)
    try:
        with output:
            yield output
        temporary.chmod(mode)
        if replace:
            temporary.replace(destination)
        else:
            os.link(temporary, destination, follow_symlinks=False)
            temporary.unlink()
    except BaseException:
        temporary.unlink(missing_ok=True)
        raise


def atomic_bytes(destination: Path, contents: bytes, mode: int = 0o644) -> None:
    with atomic_output(destination, mode) as output:
        output.write(contents)


def preserve_game_casing(install: Path, files: dict[Path, tuple[Path, bool]],
                         directories: list[Path]) -> list[Path]:
    # Resolve only the installed directories used by this dump. Extra assets
    # stay in place, and a case-only source rename still compares the old bytes.
    indices: dict[Path, dict[str, list[Path]]] = {}

    def installed_name(parent: Path, name: str) -> Path:
        if parent not in indices:
            no_links(parent)
            index: dict[str, list[Path]] = {}
            if parent.is_dir():
                for path in parent.iterdir():
                    index.setdefault(path.name.casefold(), []).append(path)
            indices[parent] = index
        matches = indices[parent].get(name.casefold(), [])
        if len(matches) > 1:
            raise SetupError(f'Ambiguous Windows filename casing in {parent}: {name}')
        return matches[0] if matches else parent / name

    if not directories:
        return directories
    root = directories[0]
    if installed_name(root.parent, root.name) != root:
        raise SetupError(f'Installed game directory must use the name {root.name}: {root.parent}')
    resolved = {root: root}
    for directory in directories[1:]:
        resolved[directory] = installed_name(resolved[directory.parent], directory.name)
    for relative, (origin, immutable) in list(files.items()):
        if not immutable:
            continue
        parent = resolved.get(install / relative.parent)
        if parent is None:
            raise SetupError(f'Source changed during setup. Rerun with a stable copy: {origin}')
        destination = installed_name(parent, relative.name).relative_to(install)
        if destination != relative:
            files[destination] = files.pop(relative)
    return [resolved[directory] for directory in directories]


def setup(source: Path, game_dir: Path | None, install: Path, crt_dir: Path | None = None,
          umu_archive: Path | None = None, proton_archive: Path | None = None,
          skip_download: bool = False, check: bool = False, wsl: bool | None = None) -> dict:
    if not install.is_absolute():
        raise SetupError(f'--install-dir must be an absolute Linux path: {install}')
    no_links(install)  # Check the user-supplied spelling before resolve hides aliases.
    source = absolute(source, '--source')
    game = absolute(game_dir or source / 'Darkness', '--game-dir')
    install = absolute(install, '--install-dir')
    crt = absolute(crt_dir, '--crt-dir') if crt_dir else None
    for archive, label in ((umu_archive, '--umu-archive'), (proton_archive, '--proton-archive')):
        if archive is not None:
            absolute(archive, label)
    validate_install(install, source, game)
    wsl = is_wsl2() if wsl is None else wsl
    print('Reading the complete release and original game file list...', flush=True)
    files, source_hashes = source_files(source, game, crt, wsl)
    game_directories = [install / 'game/Darkness']
    for current, dirs, _ in os.walk(game, followlinks=False, onerror=fail_game_walk):
        for name in dirs:
            relative = (Path(current) / name).relative_to(game)
            parts = list(relative.parts)
            if parts[0].casefold() in ('content', 'system'):
                parts[0] = {'content': 'Content', 'system': 'System'}[parts[0].casefold()]
            game_directories.append(install / 'game/Darkness' / Path(*parts))

    # Lock the directory itself so read-only checks create no lock file.
    # Compare the current generation only after acquiring the lock.
    import fcntl
    if check:
        if not install.is_dir():
            raise SetupError('Linux installation is missing. Run setup first.')
    else:
        install.mkdir(parents=True, exist_ok=True, mode=0o700)
    fd = os.open(install, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
    try:
        try:
            fcntl.flock(fd, (fcntl.LOCK_SH if check else fcntl.LOCK_EX) | fcntl.LOCK_NB)
        except BlockingIOError as exc:
            raise SetupError('Installation busy. Close the game or wait for setup to finish.') from exc
        return sync_install(source, game, install, files, game_directories, umu_archive,
                            proton_archive, skip_download, check, wsl, source_hashes=source_hashes)
    finally:
        os.close(fd)


def sync_install(source: Path, game: Path, install: Path, files: dict[Path, tuple[Path, bool]],
                 game_directories: list[Path], umu_archive: Path | None, proton_archive: Path | None,
                 skip_download: bool, check: bool, wsl: bool, *,
                 source_hashes: dict[Path, str] | None = None) -> dict:
    source_hashes = source_hashes or {}
    marker = install / UPDATE_MARKER
    no_links(marker)
    if marker.exists():
        if check:
            raise SetupError('Linux installation incomplete. Rerun setup with the same source.')
        if (not marker.is_file() or marker.stat().st_size != len(UPDATE_MESSAGE)
                or marker.read_bytes() != UPDATE_MESSAGE):
            raise SetupError(f'Unexpected installation marker. Preserving it: {marker}')
    # Retain existing Windows filename casing instead of creating two DLLs
    # differing only by case on ext4 during a redist/release update.
    release_destination = install / 'game/build_native/Release'
    existing_names = names_in(release_destination) if release_destination.is_dir() else {}
    for relative in list(files):
        if relative.parent == Path('game/build_native/Release'):
            existing = existing_names.get(relative.name.casefold())
            if existing and existing.name != relative.name:
                files[relative.with_name(existing.name)] = files.pop(relative)
    game_directories = preserve_game_casing(install, files, game_directories)
    manifest_path = install / MANIFEST
    old = read_install_manifest(manifest_path)
    launch_relative = Path('game/Launch.sh')
    recovering_launch = bool(old) and not (install / launch_relative).exists()
    plan, hashes = [], {}
    print('Comparing release and complete original game files by SHA256; large dumps may take several minutes...', flush=True)
    for relative, (origin, immutable) in sorted(files.items(), key=lambda pair: str(pair[0])):
        destination = install / relative
        no_links(destination)
        digest = source_hashes.get(origin) or hash_file(origin)
        if (recovering_launch and relative == launch_relative and origin not in source_hashes
                and digest != old['files'].get(str(relative))):
            raise SetupError('Missing game/Launch.sh requires its recorded source or a checksum-verified release.')
        hashes[str(relative)] = digest
        if destination.exists():
            if not destination.is_file():
                raise SetupError(f'Copy destination is not a regular file: {destination}')
            current = hash_file(destination)
            if current == digest:
                continue
            if immutable:
                raise SetupError(f'Original game bytes differ; refusing to replace an existing asset: {destination}')
            if current != old.get('files', {}).get(str(relative)):
                raise SetupError(f'Destination was modified or is unmanaged; preserving it: {destination}')
        plan.append((origin, destination))
    profile = old.get('managed_profile')
    requested = os.environ.get('RECOMPLAUNCHER_DATA')
    if not check and requested:
        selected = Path(requested)
        if not selected.is_absolute() or '..' in selected.parts:
            raise SetupError('RECOMPLAUNCHER_DATA must be an absolute Linux directory.')
        no_links(selected)
        profile = '..' if selected == install.parent and install.name == 'linux-install' else str(selected)
    if profile is not None and (not isinstance(profile, str) or not profile or '\0' in profile or
                                (profile != '..' and not Path(profile).is_absolute())):
        raise SetupError('Invalid stored managed profile. Preserve this installation.')
    launcher = launcher_text(install, wsl, profile).encode()
    launcher_path = install / 'play-linux.sh'
    no_links(launcher_path)
    previous_launcher = None
    if launcher_path.exists():
        if not launcher_path.is_file():
            raise SetupError(f'Installed launcher is not an ordinary file; preserving it: {launcher_path}')
        previous_launcher = launcher_path.read_bytes()
    replace_launcher = previous_launcher != launcher
    if (not check and replace_launcher and previous_launcher is not None and
            hashlib.sha256(previous_launcher).hexdigest() != old.get('launcher_sha256')):
        raise SetupError(f'Installed launcher was modified or is unmanaged; preserving it: {launcher_path}')
    tools_ready = {spec.name: installed_tool(spec, install, old) for spec in (UMU, PROTON)}
    for name in ('linux-data', 'linux-cache', 'linux-data/umu'):
        no_links(install / name)
    directories = [install / name for name in ('ge-prefix', 'wsl-pv', 'evidence')]
    directories += game_directories
    for directory in directories:
        no_links(directory)
        if directory.exists() and not directory.is_dir():
            raise SetupError(f'Expected private directory: {directory}')
        if directory in (install / 'wsl-pv', install / 'evidence') and directory.exists():
            info = directory.stat()
            if hasattr(os, 'geteuid') and (info.st_uid != os.geteuid() or info.st_mode & 0o022):
                raise SetupError(f'Runtime/evidence directory must belong to you and not be writable by others: {directory}')
    if check:
        if not install.is_dir() or install.stat().st_mode & 0o077:
            raise SetupError('Linux installation directory must be private (0700); rerun setup to repair it.')
        if plan or not all(tools_ready.values()) or replace_launcher:
            raise SetupError('Linux setup is missing or differs from the source; run setup without --check.')
        if not os.access(launcher_path, os.X_OK) or any(not directory.is_dir() for directory in directories):
            raise SetupError('Linux setup is missing executable permissions or private runtime folders.')
        for relative in (Path('game/Launch.sh'), Path('wsl_graphics.py')):
            if relative in files and not os.access(install / relative, os.X_OK):
                raise SetupError(f'Linux launcher/hook is not executable: {install / relative}')
        if any((install / name).stat().st_mode & 0o077 for name in ('wsl-pv', 'evidence')):
            raise SetupError('WSL runtime/evidence folders must have private 0700 permissions; rerun setup to repair them.')
        print(f'Linux setup ready: {launcher_path}')
        return old
    # Resolve and validate archives before changing game/release files.
    if install.stat().st_mode & 0o077:
        install.chmod(0o700)
    missing_runner = missing_managed_umu(install, old)
    archives = {spec.name: get_archive(spec, supplied, install, skip_download,
                                      local_repair=spec is UMU and missing_runner is not None)
                for spec, supplied in ((UMU, umu_archive), (PROTON, proton_archive)) if not tools_ready[spec.name]}
    for spec in (UMU, PROTON):
        if spec.name in archives:
            with tarfile.open(archives[spec.name], 'r:*') as bundle:
                archive_members(bundle, spec.root, install / '.validation-unused')
    tools = dict(old.get('tools', {}))
    for spec in (UMU, PROTON):
        if spec.name in archives:
            if (install / spec.root).exists() or (install / spec.root).is_symlink():
                tools[spec.name] = adopt_tool(
                    spec, archives[spec.name], install, missing_runner=missing_runner if spec is UMU else None)
            else:
                tools[spec.name] = install_tool(spec, archives[spec.name], install)
    # An interrupted update must remain unplayable even with an old, valid
    # manifest. Publish the guarded launcher before replacing the first file.
    if (plan or replace_launcher) and not marker.exists():
        atomic_bytes(marker, UPDATE_MESSAGE, 0o600)
    if replace_launcher:
        atomic_bytes(launcher_path, launcher, 0o755)
    if plan:
        print(f'Copying {len(plan)} changed/missing files as real Linux files; preserving existing saves/settings/prefix...', flush=True)
    for origin, destination in plan:
        # Stream copies to real files. Never link the Windows dump into Wine.
        mode = 0o755 if destination.name in ('Launch.sh', 'wsl_graphics.py') else 0o644
        relative = destination.relative_to(install)
        expected = hashes[str(relative)]
        replace = not (recovering_launch and relative == launch_relative)
        with origin.open('rb') as original, atomic_output(destination, mode, replace=replace) as output:
            if stream_digest(original, output) != expected:
                raise SetupError(f'Source changed during setup. Rerun with a stable copy: {origin}')
    # Preserve every existing prefix/save/settings file and all extra assets.
    for directory in directories:
        directory.mkdir(mode=0o700, exist_ok=True)
    for name in ('wsl-pv', 'evidence'):
        directory = install / name
        if directory.stat().st_mode & 0o077:
            directory.chmod(0o700)
    if launcher_path.stat().st_mode & 0o777 != 0o755:
        launcher_path.chmod(0o755)
    for relative in (Path('game/Launch.sh'), Path('wsl_graphics.py')):
        if relative in files:
            destination = install / relative
            if destination.stat().st_mode & 0o777 != 0o755:
                destination.chmod(0o755)
    manifest = {'setup_version': VERSION, 'source': str(source), 'game_source': str(game),
                'wsl2': wsl, 'files': hashes, 'tools': tools,
                'launcher_sha256': hashlib.sha256(launcher).hexdigest()}
    if profile:
        manifest['managed_profile'] = profile
    contents = (json.dumps(manifest, indent=2, sort_keys=True) + '\n').encode()
    if not manifest_path.exists() or manifest_path.read_bytes() != contents:
        atomic_bytes(manifest_path, contents)
    if marker.exists():
        marker.unlink()
    print(f'Linux setup ready. Play: {launcher_path}\nRead-only check: {launcher_path} check')
    if wsl:
        print('WSL uses the tested 640x360 / 30 FPS defaults. Override with --width W --height H --fps N.')
    print('UMU may download its Steam runtime on first play; setup does not launch the game.')
    return manifest


def main(argv: list[str] | None = None) -> int:
    if sys.version_info < (3, 10):
        print('Linux setup requires Python 3.10 or newer.', file=sys.stderr)
        return 1
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source', required=True, type=Path, help='Absolute Linux-accessible release/project root')
    parser.add_argument('--game-dir', type=Path, help='Complete owned dump (default: SOURCE/Darkness)')
    parser.add_argument('--install-dir', '--build-dir', type=Path,
                        help='Portable directory (default: SOURCE-linux beside the release, '
                             'or ~/.local/share/darkrecomp for a source on /mnt/<drive>)')
    parser.add_argument('--crt-dir', type=Path, help='Linux-accessible Visual Studio x64 CRT redist directory')
    parser.add_argument('--umu-archive', type=Path, help='Local pinned UMU archive for offline installation')
    parser.add_argument('--proton-archive', type=Path, help='Local pinned GE-Proton archive for offline installation')
    parser.add_argument('--skip-download', action='store_true', help='Fail instead of downloading missing tool archives')
    parser.add_argument('--check', action='store_true', help='Read-only validation; no downloads, copies or prefix changes')
    args = parser.parse_args(argv)
    if sys.platform != 'linux':
        parser.error('Run this helper inside Linux/WSL; Windows users should use SetupLinux.cmd.')
    try:
        install = args.install_dir or default_install(args.source)
        setup(args.source, args.game_dir, install, args.crt_dir,
              args.umu_archive, args.proton_archive, args.skip_download, args.check)
    except (SetupError, OSError, ValueError, tarfile.TarError) as error:
        print(f'Linux setup failed: {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
