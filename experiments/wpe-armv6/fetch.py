"""Fetch hash-pinned Raspbian ARMv6 packages and the WPE source archive."""
from pathlib import Path
from concurrent.futures import ThreadPoolExecutor
import hashlib
import sys
import urllib.request

dest = Path(sys.argv[1])
dest.mkdir(exist_ok=True, parents=True)
mirrors = ['https://archive.raspbian.org/raspbian/',
           'https://raspbian.raspberrypi.com/raspbian/',
           'https://mirror1.it.ox.ac.uk/sites/archive.raspbian.org/archive/raspbian/']

def fetch(line):
    sha, path = line.split()
    out = dest / Path(path).name
    if out.exists() and hashlib.sha256(out.read_bytes()).hexdigest() == sha:
        return True
    urls = [path] if path.startswith('https://') else [m + path for m in mirrors]
    for url in urls:
        try:
            with urllib.request.urlopen(url, timeout=55) as response:
                body = response.read()
            if hashlib.sha256(body).hexdigest() != sha:
                raise ValueError('unexpected digest')
            out.write_bytes(body)
            return True
        except (OSError, ValueError) as err:
            reason = str(err)
    print(out.name, reason, flush=True)
    return False

lines = Path(__file__).with_name('raspbian.lock').read_text().splitlines()
lines.append('2f411b692bb4c2a924d9bddf0c794fd69a24931ad836d6a93c9a65f5adb0357f  https://wpewebkit.org/releases/wpewebkit-2.48.1.tar.xz')
with ThreadPoolExecutor(6) as pool:
    ok = sum(pool.map(fetch, lines))
print(ok, 'verified of', len(lines))
sys.exit(ok != len(lines))
