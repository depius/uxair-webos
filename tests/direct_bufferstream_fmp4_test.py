"""Generate clear HLS and exercise real HTTP, FFmpeg and simulated BUFFERSTREAM."""
from collections import Counter
from fractions import Fraction
import functools
import hashlib
import http.server
import json
import os
from pathlib import Path
import re
import socket
import struct
import subprocess
import tempfile
import threading
import time
from urllib.parse import urlsplit
from urllib.request import urlopen

ROOT = Path(__file__).resolve().parents[1]
HEADER = '#EXTM3U\n#EXT-X-VERSION:7\n#EXT-X-TARGETDURATION:2\n#EXT-X-PLAYLIST-TYPE:VOD\n'


def generate(directory, rate, seconds, video=True, split_tracks=False, silent_1080p=False, codec='avc',
             audio_codec='aac', channels=2, container='fmp4', size=None, fps=30,
             transfer=None, audio_source=None, signed_offsets=False):
    directory.mkdir()
    audio = f'anullsrc=cl=stereo:r={rate}' if silent_1080p else f'sine=frequency=440:sample_rate={rate}'
    command = ['ffmpeg', '-nostdin', '-v', 'error']
    if audio_source:
        command += ['-i', str(audio_source), '-c:a', 'copy']
    elif audio_codec != 'none':
        if channels == 6:
            # Put the signal in the center channel to exercise downmixing.
            audio = f'aevalsrc=0|0|0.2*sin(2*PI*440*t)|0|0|0:s={rate}:c=5.1'
        encoders = {'mp3': 'libmp3lame', 'opus': 'libopus'}
        command += ['-f', 'lavfi', '-i', audio, '-ac', str(channels), '-c:a', encoders.get(audio_codec, audio_codec)]
        if audio_codec == 'aac':
            command += ['-profile:a', 'aac_low']
    if audio_codec == 'flac':
        command += ['-frame_size', '4608']
    if video:
        geometry = size or ('160x96' if codec == 'av1' else '1920x1080' if silent_1080p else '640x480')
        pattern = 'color=c=blue:' if size else 'testsrc2='
        command[4:4] = ['-f', 'lavfi', '-i', f'{pattern}size={geometry}:rate={fps}']
        if transfer:
            command += ['-color_primaries', 'bt2020', '-color_trc', transfer, '-colorspace', 'bt2020nc']
        if codec in ('hevc', 'cra', 'main10'):
            open_gop = int(codec == 'cra')
            command += ['-c:v', 'libx265', '-preset', 'ultrafast', '-tag:v', 'hvc1',
                        '-x265-params', f'log-level=error:pools=none:frame-threads=1:keyint={round(2*Fraction(fps))}:min-keyint={round(2*Fraction(fps))}:scenecut=0:open-gop={open_gop}:bframes=2',
                        '-profile:v', 'main10' if codec == 'main10' else 'main',
                        '-pix_fmt', 'yuv420p10le' if codec == 'main10' else 'yuv420p']
        elif codec == 'av1':
            command += ['-c:v', 'libaom-av1', '-cpu-used', '8', '-threads:v', '2', '-g', '60', '-pix_fmt', 'yuv420p']
        else:
            command += ['-c:v', 'libx264', '-threads:v', '2', '-preset', 'veryfast', '-profile:v', 'high',
                        '-pix_fmt', 'yuv420p', '-bf', '2', '-g', '60', '-sc_threshold', '0']
    command += ['-t', str(seconds), '-f', 'hls', '-hls_time', '2', '-hls_list_size', '0', '-hls_segment_type', container]
    if container == 'fmp4':
        command += ['-hls_fmp4_init_filename', 'init.mp4', '-hls_segment_filename', 'part%d.m4s']
    command += ['media.m3u8']
    movflags = ('+separate_moof' if split_tracks else '') + ('+negative_cts_offsets' if signed_offsets else '')
    if movflags:
        command[-1:-1] = ['-hls_segment_options', 'movflags=' + movflags]
    if audio_codec == 'flac':
        command[-1:-1] = ['-strict', '-2', '-hls_segment_options', 'strict=-2']
    subprocess.run(command, cwd=directory, check=True, timeout=35)


def shift_video_tfdt(fragment, delta):
    data = bytearray(fragment)

    def boxes(first, end):
        while first < end:
            size, kind = struct.unpack_from('>I4s', data, first)
            assert 8 <= size <= end-first
            yield kind, first+8, first+size
            first += size

    for kind, start, stop in boxes(0, len(data)):
        if kind != b'moof':
            continue
        for kind, start, stop in boxes(start, stop):
            if kind != b'traf':
                continue
            fields = {kind: start for kind, start, _ in boxes(start, stop)}
            if struct.unpack_from('>I', data, fields[b'tfhd']+4)[0] != 1:
                continue
            pos = fields[b'tfdt']
            fmt = '>Q' if data[pos] == 1 else '>I'
            base = struct.unpack_from(fmt, data, pos+4)[0]
            struct.pack_into(fmt, data, pos+4, base+delta)
            return data
    raise AssertionError('fixture video tfdt missing')


def repeat_last_video_sample(source, second_index=3):
    first = (source / f'part{second_index-1}.m4s').read_bytes()
    second = (source / f'part{second_index}.m4s').read_bytes()
    init_data = (source / 'init.mp4').read_bytes()
    probe = source / 'probe.mp4'
    probe.write_bytes(init_data + first)
    info = json.loads(subprocess.check_output([
        'ffprobe', '-v', 'error', '-show_entries', 'packet=pos,size,pts,dts,duration', '-of', 'json', str(probe)]))
    last = {key: int(value) for key, value in info['packets'][-1].items()}
    pos = last['pos'] - len(init_data)
    packet = first[pos:pos+last['size']]
    assert len(packet) == last['size']
    tfdt = second.index(b'tfdt') + 4
    start = struct.unpack_from('>Q' if second[tfdt] else '>I', second, tfdt+4)[0]
    seq = struct.unpack_from('>I', second, second.index(b'mfhd')+8)[0]

    def box(kind, payload):
        return struct.pack('>I4s', 8+len(payload), kind) + payload

    def moof(offset):
        header = box(b'tfhd', struct.pack('>II', 0x020000, 1))
        time = box(b'tfdt', struct.pack('>IQ', 0x01000000, start-last['duration']))
        run = box(b'trun', struct.pack('>IIIIIIi', 0x01000f01, 1, offset, last['duration'], len(packet),
                                      0x01010000, last['pts']-last['dts']))
        return box(b'moof', box(b'mfhd', struct.pack('>II', 0, seq-1)) + box(b'traf', header + time + run))

    head = moof(len(moof(0))+8)
    return head + box(b'mdat', packet) + second[second.index(b'moof')-4:]


def repeat_audio_pes_clock(source):
    """Repeat one AAC PES clock in an otherwise unchanged generated clear TS."""
    data = bytearray(source.read_bytes())
    first_pts = None
    for start in range(0, len(data), 188):
        assert data[start] == 0x47
        if not data[start + 1] & 0x40 or not data[start + 3] & 0x10:
            continue
        p = start + 4
        if data[start + 3] & 0x20:
            p += 1 + data[p]
        if (p + 14 > start + 188 or data[p:p + 3] != b'\x00\x00\x01' or
                not 0xc0 <= data[p + 3] <= 0xdf or data[p + 7] >> 6 != 2):
            continue
        if first_pts is None:
            first_pts = data[p + 9:p + 14]
        else:
            assert first_pts != data[p + 9:p + 14]
            data[p + 9:p + 14] = first_pts
            return data
    raise AssertionError('generated AAC transport stream has fewer than two PTS anchors')


def aac_sample(root, profile, fixture, digest):
    source = root / (profile + '.mp4')
    local = os.environ.get('UXAIR_AAC_FIXTURES')
    if local:
        data = (Path(local) / Path(fixture).name).read_bytes()
    else:
        with urlopen('https://fate-suite.ffmpeg.org/aac/' + fixture, timeout=18) as response:
            data = response.read(1024 * 1024)
    assert hashlib.sha256(data).hexdigest() == digest
    source.write_bytes(data)
    info = json.loads(subprocess.check_output(['ffprobe', '-v', 'error', '-select_streams', 'a:0',
                                               '-show_entries', 'stream=profile', '-of', 'json', str(source)]))
    assert info['streams'][0]['profile'] == profile
    return source


def entry(path):
    return f'#EXTINF:2.000,\n{path}\n'


def init(path):
    return f'#EXT-X-MAP:URI="{path}"\n'


class FixtureServer(http.server.SimpleHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_GET(self):
        url = urlsplit(self.path)
        if url.path in ('/cookie-entry', '/cross-entry'):
            assert url.query == 'sig=PRIVATE'
            self.send_response(302)
            location = 'cookie-target?sig=PRIVATE' if url.path == '/cookie-entry' else self.server.cross
            self.send_header('Location', location)
            self.send_header('Set-Cookie', 'media-auth=SECRET; Path=/; HttpOnly')
            self.end_headers()
            return
        if url.path in ('/cookie-target', '/cross-target'):
            assert url.query == 'sig=PRIVATE'
            cookie = self.headers.get('Cookie', '')
            if url.path == '/cross-target':
                assert not cookie, 'media cookie escaped to another origin'
            elif cookie != 'media-auth=SECRET':
                self.send_error(403)
                return
            self.path = '/cookie-media.m3u8'
        if url.path == '/av1-alias':
            self.send_response(302)
            self.send_header('Location', '/av1/media.m3u8')
            self.end_headers()
            return
        if url.path == '/gone.m4s':
            self.send_error(410)
            return
        if url.path in ('/expired', '/unauthorized'):
            self.send_error(403 if url.path == '/expired' else 401)
            return
        if url.path == '/redirect':
            self.send_response(302)
            self.send_header('Location', '/clip/media.m3u8')
            self.end_headers()
            return
        if url.path == '/startup-align.m3u8':
            self.server.align_requests += 1
            time.sleep(.35)
            self.send_response(302)
            self.send_header('Location', '/clip/media.m3u8')
            self.end_headers()
            return
        if url.path == '/slow-switch.m3u8':
            self.server.slow_requests += 1
            time.sleep(6)
            return
        if url.path not in ('/ranges.bin', '/bad-range.bin'):
            super().do_GET()
            return
        assert url.query == 'token=PRIVATE'
        match = re.fullmatch(r'bytes=(\d+)-(\d+)', self.headers['Range'])
        assert match
        start, end = map(int, match.groups())
        assert 0 <= start <= end < len(self.server.packed)
        self.server.requests[url.path, start, end] += 1
        self.send_response(206)
        content_start = start + (url.path == '/bad-range.bin')
        self.send_header('Content-Range', f'bytes {content_start}-{end}/{len(self.server.packed)}')
        self.send_header('Content-Length', str(end + 1 - start))
        self.end_headers()
        try:
            self.wfile.write(self.server.packed[start:end + 1])
        except (BrokenPipeError, ConnectionResetError):
            pass


with tempfile.TemporaryDirectory(prefix='uxair-fmp4-') as folder:
    root = Path(folder)
    generate(root / 'clip', 22050, 8)
    generate(root / 'next', 44100, 4, split_tracks=True)
    generate(root / 'audio', 44100, 4, video=False)
    generate(root / 'silent', 44100, 4, silent_1080p=True)
    generate(root / 'hevc', 44100, 8, codec='hevc')
    generate(root / 'cra', 44100, 8, codec='cra')
    generate(root / 'hevc-24', 44100, 8, codec='hevc', fps=24)
    generate(root / 'hevc-ntsc', 44100, 8, codec='hevc', fps='30000/1001')
    generate(root / 'hevc-repeat', 44100, 8, codec='hevc', audio_codec='none')
    generate(root / 'signed-cts', 44100, 8, codec='hevc', signed_offsets=True)
    generate(root / 'sparse', 44100, 8, codec='hevc', fps=2, audio_codec='none')
    generate(root / 'long', 44100, 94, size='640x480')
    generate(root / 'main10', 44100, 2, codec='main10')
    generate(root / 'av1', 44100, 2, codec='av1')
    generate(root / 'tall-avc', 44100, 1, size='640x1120')
    generate(root / 'mp3', 32000, 8, audio_codec='mp3', channels=1, container='mpegts')
    generate(root / 'ac3', 48000, 8, audio_codec='ac3', channels=6, container='mpegts')
    generate(root / 'eac3', 48000, 8, audio_codec='eac3', channels=6)
    generate(root / 'video-only', 44100, 8, audio_codec='none')
    generate(root / 'opus', 48000, 8, audio_codec='opus')
    generate(root / 'opus-ts', 48000, 4, audio_codec='opus', container='mpegts')
    generate(root / 'flac', 48000, 8, audio_codec='flac', channels=6)
    generate(root / 'alac', 32000, 8, audio_codec='alac', channels=1)
    generate(root / 'heaac', 48000, 7, audio_source=aac_sample(
        root, 'HE-AAC', 'al_sbr_cm_48_2.mp4',
        '7e7c0390c950eda21775d1a193e05ee703257bed85602884e7d30a8b3c65be90'))
    generate(root / 'heaac2', 44100, 7, audio_source=aac_sample(
        root, 'HE-AACv2', 'CT_DecoderCheck/File5.mp4',
        '49595c57f80deae34c2570bc227658a8d856babd978cd8151f74d43054a63ba5'))
    generate(root / 'heaac2-implicit', 44100, 7, audio_source=aac_sample(
        root, 'HE-AACv2', 'CT_DecoderCheck/File2.mp4',
        'dcd2e94da030f048938c412f6f2025468628fbf33e6e3dcf427e443bd163d2bd'))
    generate(root / 'uhd', 44100, 4, codec='hevc', size='3840x2160')
    generate(root / 'uhd-fast', 44100, 1, codec='hevc', size='3840x2160', fps=60)
    generate(root / 'uhd-hdr', 44100, 1, codec='hevc', size='3840x2160', transfer='smpte2084')
    generate(root / 'uhd-main10', 44100, 1, codec='main10', size='3840x2160')
    generate(root / 'hevc-720', 44100, 4, codec='hevc', size='1280x720')
    generate(root / 'hevc-1080', 44100, 4, codec='hevc', size='1920x1080')
    generate(root / 'hevc-1080-fast', 44100, 4, codec='hevc', size='1920x1080', fps=60)
    clock_source = root / 'clock.mp3'
    subprocess.run(['ffmpeg', '-nostdin', '-v', 'error', '-i', str(root / 'mp3/media.m3u8'),
                    '-map', '0:a:0', '-c', 'copy', str(clock_source)], check=True, timeout=12)
    subprocess.run(['build/tests/direct-bufferstream-test', str(clock_source), '--audio-clock'], cwd=ROOT, check=True, timeout=8)
    (root / 'silent-ts').mkdir()
    subprocess.run(['ffmpeg', '-nostdin', '-v', 'error', '-i', '../silent/media.m3u8',
                    '-c', 'copy', '-f', 'hls', '-hls_time', '2', '-hls_list_size', '0', 'media.m3u8'],
                   cwd=root / 'silent-ts', check=True, timeout=15)
    clip = root / 'clip'

    def playlist(name, body):
        (root / (name + '.m3u8')).write_text(HEADER + body + '#EXT-X-ENDLIST\n')

    def variant(group, location):
        return ('#EXT-X-STREAM-INF:BANDWIDTH=850000,RESOLUTION=640x480,FRAME-RATE=30,'
                f'CODECS="avc1.64001f,mp4a.40.2",AUDIO="{group}"\n{location}\n')

    external = ('#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="external",NAME="English",'
                'DEFAULT=YES,AUTOSELECT=YES,URI="audio/media.m3u8"\n')
    (root / 'master.m3u8').write_text('#EXTM3U\n' + variant('external', 'should-not-fetch.m3u8') +
                                     variant('muxed', 'redirect') + external +
                                     '#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="muxed",NAME="Embedded"\n')
    (root / 'separate.m3u8').write_text('#EXTM3U\n' + variant('external', 'clip/media.m3u8') + external)
    (root / 'eac3/master.m3u8').write_text('#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=950000,CODECS="avc1.64001f,ec-3"\nmedia.m3u8\n')
    (root / 'uhd-master.m3u8').write_text(
        '#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=4500000,RESOLUTION=3840x2160,FRAME-RATE=30,'
        'VIDEO-RANGE=SDR,CODECS="hvc1.1.6.L150.B0,mp4a.40.2"\nuhd/media.m3u8\n')
    (root / 'uhd-rejected-master.m3u8').write_text(
        (root / 'uhd-master.m3u8').read_text().replace('FRAME-RATE=30', 'FRAME-RATE=60'))
    bad_hvcc = bytearray((root / 'uhd/init.mp4').read_bytes())
    hvcc = bad_hvcc.index(b'hvcC') + 4
    bad_hvcc[hvcc] = 0
    (root / 'uhd/bad-init.mp4').write_bytes(bad_hvcc)
    playlist('uhd-malformed', init('uhd/bad-init.mp4') + entry('uhd/part0.m4s'))
    for audio in ('heaac', 'heaac2', 'flac', 'alac', 'opus'):
        codec = {'heaac': 'mp4a.40.5', 'heaac2': 'mp4a.40.29', 'flac': 'fLaC',
                 'alac': 'alac', 'opus': 'Opus'}[audio]
        (root / audio / 'master.m3u8').write_text(
            f'#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=1600000,CODECS="avc1.64001f,{codec}"\nmedia.m3u8\n')

    eac3 = root / 'eac3'
    prefix_length = (eac3 / 'init.mp4').stat().st_size
    sample = eac3 / 'packet-probe.mp4'
    sample.write_bytes((eac3 / 'init.mp4').read_bytes() + (eac3 / 'part1.m4s').read_bytes())
    packets = json.loads(subprocess.check_output(['ffprobe', '-v', 'error', '-select_streams', 'a:0',
                                                  '-show_entries', 'packet=pos', '-of', 'json', str(sample)]))
    audio_at = int(packets['packets'][0]['pos']) - prefix_length
    damaged = bytearray((eac3 / 'part1.m4s').read_bytes())
    assert damaged[audio_at:audio_at+2] == b'\x0b\x77'
    damaged[audio_at] = 0
    (eac3 / 'bad.m4s').write_bytes(damaged)
    playlist('bad-eac3', init('eac3/init.mp4') + entry('eac3/part0.m4s') + entry('eac3/bad.m4s') +
             entry('eac3/part2.m4s') + entry('eac3/part3.m4s'))
    # Invalidate a compressed packet inside the second fragment, keeping its
    # MP4 sample size and positions so the decoder owns the failure.
    bad_audio = {
        'heaac': b'\xff', 'heaac2': b'\xff', 'flac': b'\0',
        'alac': b'\x20', 'opus': b'\xff\0',
    }
    for audio, invalid_header in bad_audio.items():
        source = root / audio
        fragment = bytearray((source / 'part1.m4s').read_bytes())
        init_data = (source / 'init.mp4').read_bytes()
        sample.write_bytes(init_data + fragment)
        packets = json.loads(subprocess.check_output([
            'ffprobe', '-v', 'error', '-select_streams', 'a:0',
            '-show_entries', 'packet=pos,size', '-of', 'json', str(sample)]))
        packet = packets['packets'][2]
        at, size = int(packet['pos']) - len(init_data), int(packet['size'])
        assert 0 <= at and at + size <= len(fragment) and len(invalid_header) <= size
        padding = b'\xff' if audio in ('heaac', 'heaac2', 'alac') else b'\0'
        fragment[at:at+size] = invalid_header + padding * (size - len(invalid_header))
        (source / 'bad.m4s').write_bytes(fragment)
        (source / 'bad.m3u8').write_text((source / 'media.m3u8').read_text().replace('part1.m4s', 'bad.m4s'))
    eac3_pair=entry('eac3/part0.m4s')+entry('eac3/part1.m4s')
    playlist('eac3-boundary', init('eac3/init.mp4') + eac3_pair + '#EXT-X-DISCONTINUITY\n' + eac3_pair)
    (root / 'cookie-media.m3u8').write_text((clip / 'media.m3u8').read_text().replace('"init.mp4"', '"clip/init.mp4"').replace('\npart', '\nclip/part'))
    def codec_variant(uri, codecs, rate, video_range='SDR'):
        return f'#EXT-X-STREAM-INF:BANDWIDTH={rate},CODECS="{codecs},mp4a.40.2",VIDEO-RANGE={video_range}\n{uri}\n'
    avc = 'avc1.64001f'
    hevc = 'hvc1.1.6.L93.B0'
    (root / 'codec-master.m3u8').write_text('#EXTM3U\n' + codec_variant('hevc/media.m3u8', hevc, 1200000) +
                                         codec_variant('av1/media.m3u8', 'av01.0.05M.08', 2000000) +
                                         codec_variant('main10/media.m3u8', 'hvc1.2.4.L93.B0', 2200000, 'PQ') +
                                         codec_variant('clip/media.m3u8', avc, 600000))
    (root / 'fallback-master.m3u8').write_text('#EXTM3U\n' + codec_variant('av1/media.m3u8', avc, 700000) +
                                            codec_variant('hevc/media.m3u8', hevc, 750000))
    (root / 'av1-only.m3u8').write_text(
        '#EXTM3U\n' + codec_variant('should-not-fetch.m3u8', 'av01.0.05M.08', 2000000))
    (root / 'third-variant.m3u8').write_text(
        '#EXTM3U\n' + codec_variant('av1/media.m3u8', avc, 2000000) +
        codec_variant('av1/media.m3u8?variant=2', hevc, 1900000) +
        codec_variant('hevc/media.m3u8', hevc, 1800000))
    source = root / 'hevc'
    for name, delta in [('gap', 300), ('backward', -12288), ('large-gap', 12288)]:
        body = init('hevc/init.mp4')
        for i in range(4):
            original = f'part{i}.m4s'
            filename = original
            if i == 3:
                filename = f'{name}-{original}'
                (source / filename).write_bytes(shift_video_tfdt((source / original).read_bytes(), delta))
            body += entry(f'hevc/{filename}')
        playlist(name, body)

    def ranked(uri, codec, geometry, fps=30, peak=1800000, average=1200000, video_range='SDR'):
        return ('#EXT-X-STREAM-INF:' + f'BANDWIDTH={peak},AVERAGE-BANDWIDTH={average},'
                f'RESOLUTION={geometry},FRAME-RATE={fps},VIDEO-RANGE={video_range}' +
                (f',CODECS="{codec}"' if codec else '') + f'\n{uri}\n')

    def master(name, *variants):
        (root / (name + '.m3u8')).write_text('#EXTM3U\n' + ''.join(variants))

    av1 = ranked('not-requested.m3u8', 'av01.0.05M.08,mp4a.40.2', '1920x1080')
    h264 = ranked('clip/media.m3u8', avc + ',mp4a.40.2', '640x480')
    hdr = ranked('not-requested-hdr.m3u8', 'hvc1.2.4.L150.B0,mp4a.40.2', '3840x2160', video_range='PQ')
    master('phase46-avc', av1, hdr, av1.replace('not-requested', 'also-not-requested'),
           ranked('not-requested-audio.m3u8', avc + ',mp4a.40.99', '1920x1080'), h264)
    # A plausible declaration must not override the actual SPS. This first
    # variant is AVC, but its height exceeds this Direct Video path's limit.
    master('actual-avc-format-fallback', av1,
           ranked('tall-avc/media.m3u8', avc + ',mp4a.40.2', '1920x1080'), h264)
    ts_audio = root / 'audio-clock'
    generate(ts_audio, 32000, 2, container='mpegts')
    first_ts = next(ts_audio.glob('*.ts'))
    (root / 'repeat-audio-clock.ts').write_bytes(repeat_audio_pes_clock(first_ts))
    playlist('repeat-audio-clock', entry('repeat-audio-clock.ts'))
    playlist('first-fragment-gone', init('clip/init.mp4') + entry('gone.m4s'))
    # The third GET cannot start until the main thread has taken two jobs.
    # A missing late segment must not silently switch rendition/decoder epochs.
    playlist('late-missing-fragment', init('clip/init.mp4') + entry('clip/part0.m4s') +
             entry('clip/part1.m4s') + entry('absent.m4s'))
    playlist('missing-ranged-init', '#EXT-X-MAP:URI="absent.mp4",BYTERANGE="64@0"\n' + entry('clip/part0.m4s'))
    playlist('gone-ranged-fragment', init('clip/init.mp4') + '#EXTINF:2,\n#EXT-X-BYTERANGE:64@0\ngone.m4s\n')
    for case, uri in [('missing-map-range', 'missing-ranged-init.m3u8'), ('gone-fragment-range', 'gone-ranged-fragment.m3u8'),
                      ('bad-range', 'bad-range-response.m3u8'), ('late-missing', 'late-missing-fragment.m3u8'),
                      ('missing-playlist', 'absent.m3u8'), ('missing-init', 'missing-init.m3u8'),
                      ('gone-fragment', 'first-fragment-gone.m3u8'), ('forbidden', 'expired')]:
        master('startup-' + case, ranked(uri, avc + ',mp4a.40.2', '1920x1080'), h264)
    master('phase46-uhd', av1,
           ranked('uhd/media.m3u8', 'hvc1.1.6.L150.B0,mp4a.40.2', '3840x2160', peak=4000000))
    master('phase46-quality', av1, h264,
           ranked('hevc-720/media.m3u8', hevc + ',mp4a.40.2', '1280x720'),
           ranked('must-not-fetch-low-average.m3u8', hevc + ',mp4a.40.2', '1280x720', average=500000))
    master('phase46-unknown', ranked('clip/media.m3u8', '', '640x480'))
    master('phase46-exhausted', ranked('av1/media.m3u8', avc, '640x480'),
           ranked('av1-alias', '', '640x480'))

    for case, source_name, delta in (('overlap-33', 'hevc', -512), ('overlap-208', 'hevc-24', -2560)):
        source = root / source_name
        (source / 'overlap.m4s').write_bytes(shift_video_tfdt((source / 'part3.m4s').read_bytes(), delta))
        playlist(case, init(f'{source_name}/init.mp4') +
                 ''.join(entry(f'{source_name}/part{i}.m4s') for i in range(3)) + entry(f'{source_name}/overlap.m4s'))

    source = root / 'hevc-repeat'
    (source / 'repeat.m4s').write_bytes(repeat_last_video_sample(source))
    (source / 'repeat.m3u8').write_text((source / 'media.m3u8').read_text().replace('part3.m4s','repeat.m4s'))

    prefix = b'unused!'
    init_bytes = (clip / 'init.mp4').read_bytes()
    packed = bytearray(prefix + init_bytes)
    requests = Counter({('/ranges.bin', len(prefix), len(packed) - 1): 1})
    ranged_init = f'#EXT-X-MAP:URI="ranges.bin?token=PRIVATE",BYTERANGE="{len(init_bytes)}@{len(prefix)}"\n'
    ranged = ranged_init
    for i in range(4):
        fragment = (clip / f'part{i}.m4s').read_bytes()
        offset = f'@{len(packed)}' if i == 0 else ''
        ranged += f'#EXTINF:2,\n#EXT-X-BYTERANGE:{len(fragment)}{offset}\nranges.bin?token=PRIVATE\n'
        requests['/ranges.bin', len(packed), len(packed) + len(fragment) - 1] = 1
        packed.extend(fragment)
    packed.extend(b'never requested')
    playlist('ranges', ranged)
    playlist('invalid-range', ranged_init + '#EXTINF:2,\n#EXT-X-BYTERANGE:100\nranges.bin?token=PRIVATE\n')
    playlist('invalid-map-range', ranged.replace(f'@{len(prefix)}"', '"', 1))
    playlist('bad-range-response', ranged.replace('ranges.bin', 'bad-range.bin'))
    playlist('ignored-range', ranged.replace('ranges.bin', 'ignored-range.bin'))
    (root / 'ignored-range.bin').write_bytes(packed)

    head = init('clip/init.mp4') + entry('clip/part0.m4s') + entry('clip/part1.m4s')
    playlist('boundary', head + '#EXT-X-DISCONTINUITY\n' + entry('clip/part0.m4s') + entry('clip/part1.m4s'))
    playlist('changed-map', head + init('next/init.mp4') + entry('next/part0.m4s') + entry('next/part1.m4s'))
    playlist('hevc-boundary', init('hevc/init.mp4') + entry('hevc/part0.m4s') + entry('hevc/part1.m4s') +
             '#EXT-X-DISCONTINUITY\n' + init('cra/init.mp4') + entry('cra/part0.m4s') + entry('cra/part1.m4s'))
    playlist('missing-map', entry('clip/part0.m4s'))
    playlist('missing-init', init('absent.mp4') + entry('clip/part0.m4s'))
    (root / 'bad.m4s').write_bytes(struct.pack('>I4s', 1000, b'moof'))
    playlist('malformed', init('clip/init.mp4') + entry('bad.m4s'))
    (root / 'encrypted.mp4').write_bytes(init_bytes + struct.pack('>I4s', 8, b'pssh'))
    playlist('encrypted', init('encrypted.mp4') + entry('clip/part0.m4s'))
    playlist('encrypted-playlist', '#EXT-X-KEY:METHOD=SAMPLE-AES,URI="never-fetched"\n' +
             init('clip/init.mp4') + entry('clip/part0.m4s'))
    (root / 'mpeg4.mp4').write_bytes(init_bytes.replace(b'avc1', b'mp4v'))
    playlist('unsupported', init('mpeg4.mp4') + entry('clip/part0.m4s'))
    playlist('audio-only', init('audio/init.mp4') + entry('audio/part0.m4s'))
    with (root / 'limit.m4s').open('wb') as target:
        target.truncate(8 * 1024 * 1024 + 1)
    playlist('oversized', init('clip/init.mp4') + entry('limit.m4s'))

    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as route:
        route.connect(('192.0.2.1', 9))
        ip = route.getsockname()[0]
    handler = functools.partial(FixtureServer, directory=root)
    with http.server.ThreadingHTTPServer((ip, 0), handler) as server, http.server.ThreadingHTTPServer((ip, 0), handler) as other:
        server.packed = packed
        server.cross = f'http://{ip}:{other.server_port}/cross-target?sig=PRIVATE'
        server.requests = Counter()
        server.slow_requests = 0
        server.align_requests = 0
        thread = threading.Thread(target=server.serve_forever)
        cross = threading.Thread(target=other.serve_forever)
        thread.start()
        cross.start()
        try:
            checked = subprocess.run(['build/tests/direct-bufferstream-test',
                                      f'http://{ip}:{server.server_port}', '--fmp4'],
                                     timeout=165, cwd=ROOT, env=dict(os.environ, UXAIR_DIRECT_LAN=ip),
                                     stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        finally:
            server.shutdown()
            other.shutdown()
            thread.join()
            cross.join()
        print(checked.stdout, end='')
        checked.check_returncode()
        assert {key: n for key, n in server.requests.items() if key[0] == '/ranges.bin'} == requests
        assert server.slow_requests == 1
        assert server.align_requests == 1
    for rate in (22050, 44100):
        assert re.search(rf'container=fmp4 .*aac-rate={rate} aac-channels=2 .*sps-pps=1 .*'
                         r'first-pcm-bytes=[1-9]\d* .*timestamps=valid .*tracks=2', checked.stdout)
    assert re.search(r'aac-rate=44100 .*timestamps=valid .*fragments=2', checked.stdout)
    assert 'stage=manifest-cancelled' in checked.stdout and 'stage=replace-completed' in checked.stdout
    assert re.search(r'stage=variant-init .*codec=av1 reason=unsupported-video-codec', checked.stdout)
    assert re.search(r'track=audio reason=ts-presentation-order previous-pts-ns=\d+ current-pts-ns=\d+ '
                     r'anchor-present=1 anchor-raw-pts=\d+ timebase=1/90000 prior-anchor-samples=[1-9]\d* '
                     r'sample-rate=32000', checked.stdout)
    assert 'stage=variant-alias' in checked.stdout
    assert 'action=drop-identical-video-sample' in checked.stdout
    assert re.search(r'reason=backward-dts .*gap-ns=-3333333[34]', checked.stdout)
    assert re.search(r'reason=backward-dts .*gap-ns=-20833333[34]', checked.stdout)
    assert re.search(r'video-codec-name=hevc hevc-rap=21', checked.stdout)
    assert 'stage=variant-fallback' in checked.stdout and 'attempt=2 remaining=1' in checked.stdout
    assert 'reason=backward-dts' in checked.stdout and 'reason=uncovered-gap' in checked.stdout
    assert re.search(r'reason=accepted .*gap-ns=[1-9]\d+ .*pts-correction-ns=', checked.stdout)
    assert re.search(r'pts-correction-ns=-[1-9]\d+', checked.stdout)
    assert 'stage=manifest-fetch error=http-401' in checked.stdout and 'stage=manifest-fetch error=http-403' in checked.stdout
    for codec, channels, rate in [('mp3', 1, 32000), ('ac3', 6, 48000), ('eac3', 6, 48000)]:
        assert re.search(rf'source-codec={codec} source-channels={channels} source-rate={rate} .*conversion=decode-pcm', checked.stdout)
    for codec, channels, rate in [('aac', 2, 48000), ('flac', 6, 48000), ('alac', 1, 32000), ('opus', 2, 48000)]:
        assert re.search(rf'source-codec={codec} source-channels={channels} source-rate={rate} .*conversion=decode-pcm', checked.stdout)
    assert re.search(r'source-codec=opus .*fallback=video-only reason=unsupported-audio-container', checked.stdout)
    for codec in ('flac', 'alac', 'opus'):
        assert re.search(rf'source-codec={codec} .*fallback=video-only reason=decode-error', checked.stdout)
    assert len(re.findall(r'source-codec=aac .*fallback=video-only reason=decode-error', checked.stdout)) >= 2
    assert re.search(r'geometry=3840x2160 input-fps-milli=30000 max-fps=30', checked.stdout)
    assert re.search(r'geometry=1920x1080 input-fps-milli=60000 max-fps=60', checked.stdout)
    assert 'reason=unsupported-hevc-frame-rate' in checked.stdout and 'reason=unsupported-hdr' in checked.stdout
    assert re.search(r'source-codec=eac3 .*fallback=video-only reason=decode-error', checked.stdout)
    assert 'audio=disabled' in checked.stdout
    assert 'PRIVATE' not in checked.stdout and 'SECRET' not in checked.stdout and 'http://' not in checked.stdout
