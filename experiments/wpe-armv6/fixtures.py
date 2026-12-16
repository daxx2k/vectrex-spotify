"""Build a self-contained, offline audio capability test."""
from pathlib import Path
from subprocess import run
from tempfile import TemporaryDirectory
from base64 import b64encode

page = Path('probe.html').read_text(encoding='utf-8')
with TemporaryDirectory() as folder:
    for marker, codec, ext in [('AAC', 'aac', 'm4a'), ('OPUS', 'libopus', 'webm')]:
        sample = Path(folder) / ('tone.' + ext)
        run(['ffmpeg', '-v', 'error', '-f', 'lavfi', '-i',
             'sine=frequency=440:duration=0.25', '-c:a', codec, '-b:a', '64k',
             str(sample)], check=True)
        page = page.replace('@' + marker + '@', b64encode(sample.read_bytes()).decode())
Path('probe-test.html').write_text(page, encoding='utf-8')
