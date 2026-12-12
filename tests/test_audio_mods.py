"""Check the Rust importer against the production XMA bridge on local media."""
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


def main():
    root = Path(__file__).resolve().parents[1]
    native, cargo = sys.argv[1:3]
    bank = root / 'Darkness/Content/Waves_Xenon/Streamed_IngameVideo.xwc'
    if not bank.is_file():
        print('Missing optional TV bank')
        return 77
    with tempfile.TemporaryDirectory(prefix='dark-audio-') as directory:
        work = Path(directory)
        pack = work / 'pack'
        pack.mkdir()
        subprocess.run([cargo, 'build', '--locked', '--offline', '--manifest-path',
                        root / 'tools/xwc_audio/Cargo.toml', '--target-dir', work / 'target'], check=True)
        tool = work / 'target/debug/darkrecomp-xwc-audio.exe'
        wave = 'video_consite-st'
        info = json.loads(subprocess.check_output([tool, 'raw-timeline', bank, wave]))
        if (info['rate'], info['channels']) != (48000, 2):
            return 77
        frames = info['headerDerivedFramesPerChannel']
        pcm = work / 'test.pcm'
        payload = pack / 'test.drpcm'
        command = [tool, 'pack-pcm', bank, wave, pcm, payload]
        pcm.write_bytes(b'\x00\x00')
        if subprocess.run(command).returncode == 0 or payload.exists():
            raise AssertionError('Wrong PCM length created a pack')
        pcm.write_bytes(b''.join(struct.pack('<H', 0x1234+i)*256 for i in range(frames//128)))
        subprocess.run(command, check=True)
        with payload.open('rb') as raw:
            if struct.unpack_from('<I', raw.read(28), 24)[0] != 2:
                raise AssertionError('Expected a unique initial pair for the construction clip')
        if subprocess.run(command).returncode == 0:
            raise AssertionError('Overwrote an existing pack')
        def prefix(source, name, count):
            riff = work / (name + '.wav')
            subprocess.run([tool, 'export-xma', source, name, riff], check=True)
            data = riff.read_bytes()
            start = 20 + struct.unpack_from('<I', data, 16)[0] + 12
            if data[start:start+4] != b'data':
                raise ValueError('Missing exported XMA data')
            return data[start+8:start+8+count*2048]
        packets = work / 'packets.bin'
        packets.write_bytes(prefix(bank, wave, 2))
        env = dict(os.environ, DARK_NATIVE_TEST_USER_DATA=str(work / 'userdata'), DARK_AUDIO_MOD_DIR=str(pack))
        def check_playback(loaded):
            result = subprocess.run([native, root / 'Darkness', '--pcm-replacement', packets],
                                    env=env, stdout=subprocess.PIPE, text=True, check=True)
            if ('[AudioMods] Loaded 1 PCM' in result.stdout) != loaded:
                raise AssertionError(result.stdout)
        check_playback(True)
        version3 = payload.read_bytes()
        if version3[:8] != b'DRPCM003':
            raise AssertionError('Missing source metadata')
        payload.write_bytes(b'DRPCM002' + version3[8:28] + version3[40:])
        check_playback(True)
        payload.write_bytes(version3[:36] + bytes(4) + version3[40:])
        check_playback(False)
        payload.write_bytes(version3[:-1])
        check_playback(False)
        tv = bank.with_name('Streamed_TV.xwc')
        if tv.is_file():
            target = 'video_theduskfall_shootitin'
            other = 'video_thelegends_luckystar'
            info = json.loads(subprocess.check_output([tool, 'raw-timeline', tv, target]))
            first, second = prefix(tv, target, info['packets']), prefix(tv, other, 4)
            if first[:6144] != second[:6144] or first[:8192] == second:
                raise AssertionError('Expected three identical introductory packets')
            packets.write_bytes(second + first)
            frames = info['headerDerivedFramesPerChannel']
            with pcm.open('wb') as raw:
                for i in range(frames // 128):
                    marker = (0x4321 + i) & 0xffff
                    raw.write(struct.pack('<HH', marker, marker ^ 0xffff) * 128)
            directory = work / 'stereo'
            directory.mkdir()
            replacement = directory / 'stereo.drpcm'
            subprocess.run([tool, 'pack-pcm', tv, target, pcm, replacement], check=True)
            with replacement.open('rb') as raw:
                if struct.unpack_from('<I', raw.read(28), 24)[0] != 4:
                    raise AssertionError('Wrong number of distinguishing packets')
            env['DARK_AUDIO_MOD_DIR'] = str(directory)
            subprocess.run([native, root / 'Darkness', '--pcm-prefix', packets], env=env, check=True)
    return 0


if __name__ == '__main__':
    sys.exit(main())
