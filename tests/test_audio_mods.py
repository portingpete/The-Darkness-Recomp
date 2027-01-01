"""Check the Rust importer against the production XMA bridge on local media."""
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import wave as wav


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
        ffmpeg = shutil.which(os.environ.get('DARK_FFMPEG', 'ffmpeg'))
        if ffmpeg:
            source = work / 'edited clip.wav'
            converted = work / 'converted.drpcm'
            media = [tool, 'pack-media', bank, wave, source, converted]
            def soundtrack(rate, audio):
                with wav.open(str(source), 'wb') as out:
                    out.setparams((2, 2, rate, 0, 'NONE', ''))
                    out.writeframes(audio)
            source.write_bytes(b'not an audio stream')
            if subprocess.run(media).returncode == 0 or converted.exists():
                raise AssertionError('Invalid media created a pack')
            soundtrack(48000, pcm.read_bytes() + b'\x01\x02\x03\x04'*128)
            subprocess.run(media, check=True)
            if converted.read_bytes() != version3:
                raise AssertionError('Trimming a WAV changed the kept samples')
            if subprocess.run(media).returncode == 0 or converted.read_bytes() != version3:
                raise AssertionError('Overwrote an existing media pack')
            soundtrack(24000, struct.pack('<hh', 3000, -3000)*24000)
            media[-1] = work / 'resampled.drpcm'
            subprocess.run(media, check=True)
            output = media[-1].read_bytes()
            sound = output[40 + 12*info['packets']:]
            left, right = struct.unpack_from('<hh', sound, 12000*4)
            if (len(sound) != frames*4 or abs(left-3000) > 2 or abs(right+3000) > 2 or
                    any(sound[48000*4:]) or not any(sound[47900*4:48000*4])):
                raise AssertionError('Incorrect sample rate, channels or end padding')
            # A movie can start before its first audio packet. Keep that
            # lead-in even when the stream needs resampling.
            movie = work / 'late audio.mkv'
            subprocess.run([ffmpeg, '-nostdin', '-v', 'error', '-f', 'lavfi',
                            '-i', 'color=size=16x16:rate=25:duration=2',
                            '-itsoffset', '0.5', '-i', source, '-map', '0:v', '-map', '1:a',
                            '-c:v', 'ffv1', '-c:a', 'copy', movie], check=True)
            late = work / 'late.drpcm'
            subprocess.run([*media[:-2], movie, late], check=True)
            delayed = late.read_bytes()[40 + 12*info['packets']:]
            if (len(delayed) != len(sound) or any(delayed[:23900*4]) or
                    delayed[24100*4:71900*4] != sound[100*4:47900*4] or any(delayed[72100*4:])):
                raise AssertionError('Movie soundtrack lost its half-second lead-in')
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
            # A bonus voice can have exactly the same encoded packets as
            # a regular programme. Only the intended guest bank slice wins.
            with replacement.open('r+b') as raw:
                raw.write(b'DRPCM004')
            subprocess.run([native, root / 'Darkness', '--pcm-located', packets], env=env, check=True)
            # Force the same full decoder passes through the file-backed
            # path without writing a movie's worth of PCM on every test run.
            # The extra silent tail is outside the original packet timeline.
            with replacement.open('r+b') as raw:
                raw.write(b'DRPCM003')
                enlarged = (256 << 20) + 2048
                raw.seek(16)
                raw.write(struct.pack('<I', enlarged // 4))
                raw.truncate(40 + 12 * info['packets'] + enlarged)
            subprocess.run([native, root / 'Darkness', '--pcm-prefix', packets], env=env, check=True)
    return 0


if __name__ == '__main__':
    sys.exit(main())
