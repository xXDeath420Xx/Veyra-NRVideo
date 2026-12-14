"""CertiFried build: the corresponding source of the FFmpeg DLLs in the Windows package.

The package ships FFmpeg (LGPL-2.1-or-later) built by vcpkg with an overlay port
(scripts/ci/make-ffmpeg-overlay.py: vcpkg's ffmpeg port at the vcpkg.json builtin-baseline,
version 9.0.2, plus Veyra's patches). This writes one archive with exactly that source, to be
attached to every release that carries the package (LGPL-2.1 section 4: the source from the
same place as the binaries):

  FFmpeg-<version>-source.tar.gz
    FFmpeg-<version>-source/README.txt
    FFmpeg-<version>-source/ffmpeg-n<version>.tar.gz     upstream archive vcpkg downloads (SHA512 checked)
    FFmpeg-<version>-source/vcpkg-overlay/ffmpeg/...      the port vcpkg built it with (recipe and every patch)

usage: make-ffmpeg-source.py <veyra-root> <out-dir> [--vcpkg <vcpkg checkout at the baseline>]
Without --vcpkg, ports/ffmpeg is fetched (sparse, depth 1) at the vcpkg.json builtin-baseline.
Prints "<sha256>  <file name>".
"""
import hashlib
import io
import json
import re
import subprocess
import sys
import tarfile
import tempfile
import urllib.request
from pathlib import Path

args = sys.argv[1:]
vcpkg_arg = None
if '--vcpkg' in args:
    i = args.index('--vcpkg')
    vcpkg_arg = Path(args[i + 1])
    del args[i:i + 2]
if len(args) != 2:
    sys.exit(__doc__)
veyra, out_dir = Path(args[0]).resolve(), Path(args[1]).resolve()

overlay_script = veyra / 'scripts' / 'ci' / 'make-ffmpeg-overlay.py'
overlay_text = overlay_script.read_text(encoding='utf-8')
version = re.search(r"^FFMPEG_VERSION = '([0-9.]+)'$", overlay_text, re.M).group(1)
sha512 = re.search(r"^FFMPEG_SHA512 = '([0-9a-f]{128})'$", overlay_text, re.M).group(1)
baseline = json.loads((veyra / 'vcpkg.json').read_text(encoding='utf-8'))['builtin-baseline']
if not re.fullmatch(r'[0-9a-f]{40}', baseline):
    sys.exit(f'vcpkg.json builtin-baseline is not a commit: {baseline!r}')


def run(*cmd, cwd=None):
    # Their output goes to stderr: stdout carries only the final SHA256SUMS line.
    subprocess.run(cmd, cwd=cwd, check=True, stdout=sys.stderr)


def tar_bytes(tar, name, data):
    info = tarfile.TarInfo(name)
    info.size = len(data)
    info.mtime = 0
    info.mode = 0o644
    tar.addfile(info, io.BytesIO(data))


with tempfile.TemporaryDirectory(prefix='ffmpeg-source-') as tmp:
    tmp = Path(tmp)
    vcpkg = vcpkg_arg
    if vcpkg is None:
        vcpkg = tmp / 'vcpkg'
        vcpkg.mkdir()
        run('git', 'init', '-q', '.', cwd=vcpkg)
        run('git', 'remote', 'add', 'origin', 'https://github.com/microsoft/vcpkg.git', cwd=vcpkg)
        run('git', 'sparse-checkout', 'set', '--no-cone', 'ports/ffmpeg', cwd=vcpkg)
        run('git', 'fetch', '-q', '--depth', '1', '--filter=blob:none', 'origin', baseline, cwd=vcpkg)
        # The port's files byte for byte as vcpkg has them (no CRLF conversion on Windows).
        run('git', '-c', 'advice.detachedHead=false', '-c', 'core.autocrlf=false', 'checkout', '-q', 'FETCH_HEAD', cwd=vcpkg)
    head = subprocess.run(['git', 'rev-parse', 'HEAD'], cwd=vcpkg, check=True, capture_output=True, text=True).stdout.strip()
    if head != baseline:
        sys.exit(f'vcpkg checkout is at {head}, not the builtin-baseline {baseline}')

    overlay = tmp / 'overlay'
    run(sys.executable, str(overlay_script), str(vcpkg), str(veyra), str(overlay))

    url = f'https://github.com/ffmpeg/ffmpeg/archive/n{version}.tar.gz'  # vcpkg_from_github REPO ffmpeg/ffmpeg REF n<version>
    with urllib.request.urlopen(url, timeout=300) as response:
        upstream = response.read(512 * 1024 * 1024 + 1)
    if len(upstream) > 512 * 1024 * 1024:
        sys.exit(f'{url}: larger than 512 MiB')
    got = hashlib.sha512(upstream).hexdigest()
    if got != sha512:
        sys.exit(f'{url}: SHA512 {got} is not the pinned {sha512}')

    top = f'FFmpeg-{version}-source'
    features = 'core,avcodec,avformat,avfilter,swresample,swscale,dav1d,zlib'
    readme = f"""FFmpeg {version}: corresponding source of the FFmpeg DLLs in the CertiFried build of Veyra
(avcodec, avformat, avutil, swresample, swscale and the other FFmpeg libraries of that package).

Licence: LGPL-2.1-or-later. The build enables no GPL and no nonfree part of FFmpeg.

Contents
  ffmpeg-n{version}.tar.gz      {url}
                                (SHA512 {sha512})
  vcpkg-overlay/ffmpeg/         the vcpkg port FFmpeg was built with: vcpkg's ports/ffmpeg at
                                https://github.com/microsoft/vcpkg/tree/{baseline}
                                set to version {version}, plus Veyra's patches (ps5-h264-slices,
                                deinterlace-d3d12-async, d3d12va-reference-only-pool); every patch
                                applied to the source is in this folder and listed in portfile.cmake

Build (as the fork's .github/workflows/windows-build.yml does, MSVC x64)
  git clone https://github.com/microsoft/vcpkg.git && git -C vcpkg checkout {baseline}
  vcpkg\\bootstrap-vcpkg.bat
  vcpkg\\vcpkg.exe install --classic --overlay-ports=<this folder>\\vcpkg-overlay "ffmpeg[{features}]:x64-windows"

vcpkg checks the upstream archive against the SHA512 in portfile.cmake. The program that uses these
libraries is Veyra (GPL-3.0); its source is the tagged commit of the release this archive is attached to.
"""
    out_dir.mkdir(parents=True, exist_ok=True)
    out = out_dir / f'{top}.tar.gz'
    with tarfile.open(out, 'w:gz', format=tarfile.PAX_FORMAT) as tar:
        tar_bytes(tar, f'{top}/README.txt', readme.encode('utf-8'))
        tar_bytes(tar, f'{top}/ffmpeg-n{version}.tar.gz', upstream)
        for f in sorted(p for p in (overlay / 'ffmpeg').rglob('*') if p.is_file()):
            tar_bytes(tar, f'{top}/vcpkg-overlay/ffmpeg/{f.relative_to(overlay / "ffmpeg").as_posix()}', f.read_bytes())
    print(f'{hashlib.sha256(out.read_bytes()).hexdigest()}  {out.name}')
