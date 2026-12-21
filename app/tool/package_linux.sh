#!/bin/sh
# Packs a built Linux bundle (flutter build linux --release:
# build/linux/x64/release/bundle) into the Hook App's release zip for
# app/linux-amd64: one top folder "shinphony-hook-app" holding
# shinphony_hook_app, lib/ (libflutter_linux_gtk.so, libapp.so) and data/
# (flutter_assets with version.json, icudtl.dat), the layout `app install`
# unpacks and the release pin checks. Entries are sorted, use one fixed time
# and only the modes 0755 (executables) and 0644, so the same folder always
# gives the same zip.
#
# Before packing it refuses a bundle with links, without the app, the
# Flutter library or a version.json, an app that is not an x86-64 ELF
# image, or one that loads a GPL codec library (ldd: x264, x265, FFmpeg).
#
#   sh tool/package_linux.sh <bundle-folder> <zip>
#   sh tool/package_linux.sh --check <bundle-folder>     only the checks
set -eu

usage() { echo "usage: package_linux.sh [--check] <bundle-folder> [<zip>]" >&2; exit 2; }
check_only=0
if [ "${1:-}" = --check ]; then check_only=1; shift; [ $# = 1 ] || usage; else [ $# = 2 ] || usage; fi
bundle=$1
zip=${2:-}
fail() { echo "package failed: $*" >&2; exit 1; }

[ -d "$bundle" ] || fail "no folder $bundle"
[ -f "$bundle/shinphony_hook_app" ] && [ ! -L "$bundle/shinphony_hook_app" ] || fail "no shinphony_hook_app in $bundle"
[ -f "$bundle/lib/libflutter_linux_gtk.so" ] || fail "no lib/libflutter_linux_gtk.so in $bundle"
[ -f "$bundle/data/flutter_assets/version.json" ] || fail "no data/flutter_assets/version.json in $bundle"
links=$(find "$bundle" -type l | head -n 5)
[ -z "$links" ] || fail "the bundle holds links: $links"

# The app and every library in the bundle: no GPL codec library may load.
# PACKAGE_LINUX_SKIP_LDD=1 is for tool/test_package_linux.py only (its fake
# ELF images do not load).
if [ "${PACKAGE_LINUX_SKIP_LDD:-}" = 1 ]; then
  echo "ldd check skipped (PACKAGE_LINUX_SKIP_LDD)" >&2
elif command -v ldd >/dev/null 2>&1; then
  for f in "$bundle/shinphony_hook_app" "$bundle"/lib/*.so; do
    out=$(ldd "$f" 2>&1) || fail "ldd $f: $out"
    if printf '%s\n' "$out" | grep -iE 'x264|x265|avcodec|avformat|avutil|swscale|swresample|postproc|gpl'; then
      fail "$f links a GPL codec library"
    fi
  done
  echo "ldd: no GPL codec library in the bundle"
else
  [ "$check_only" = 1 ] && fail "ldd is needed for --check"
  echo "warning: no ldd here, the GPL library check was skipped" >&2
fi

python3 -I - "$bundle" "$check_only" "$zip" <<'PY'
import json, os, stat, struct, sys, zipfile

bundle, check_only, out = sys.argv[1], sys.argv[2] == '1', sys.argv[3]
def fail(m):
    sys.exit('package failed: ' + m)

exe = os.path.join(bundle, 'shinphony_hook_app')
with open(exe, 'rb') as f:
    h = f.read(64)
# The ELF specification: magic, ELFCLASS64, little-endian, e_machine 62 (x86-64).
if len(h) < 64 or h[:4] != b'\x7fELF' or h[4] != 2 or h[5] != 1:
    fail('shinphony_hook_app is not a 64-bit little-endian ELF image')
if struct.unpack_from('<H', h, 18)[0] != 0x3E:
    fail('shinphony_hook_app is not x86-64 (linux-amd64)')
try:
    v = json.load(open(os.path.join(bundle, 'data', 'flutter_assets', 'version.json')))
    version, build = v['version'], v['build_number']
except (OSError, ValueError, KeyError, TypeError) as e:
    fail(f'version.json: {e}')
if isinstance(build, int) and not isinstance(build, bool):
    build = str(build)
if not isinstance(version, str) or not version or not isinstance(build, str) or not build:
    fail('version.json has no version and build_number')
print(f'ok: {bundle} ({version}+{build}, linux-amd64)')
if check_only:
    sys.exit(0)

if os.path.exists(out):
    fail(f'zip exists: {out}')
names = []
for root, dirs, files in os.walk(bundle):
    dirs.sort()
    for n in files:
        full = os.path.join(root, n)
        st = os.lstat(full)
        if not stat.S_ISREG(st.st_mode):
            fail(f'not a regular file: {full}')
        names.append(os.path.relpath(full, bundle).replace(os.sep, '/'))
names.sort()
tmp = out + '.tmp'
try:
    with zipfile.ZipFile(tmp, 'x', zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for n in names:
            full = os.path.join(bundle, n)
            mode = 0o755 if os.lstat(full).st_mode & 0o111 else 0o644
            info = zipfile.ZipInfo('shinphony-hook-app/' + n, date_time=(2000, 1, 1, 0, 0, 0))
            info.create_system = 3  # Unix: the mode below is read
            info.external_attr = (stat.S_IFREG | mode) << 16
            info.compress_type = zipfile.ZIP_DEFLATED
            with open(full, 'rb') as f:
                z.writestr(info, f.read())
    os.replace(tmp, out)
except BaseException:
    if os.path.exists(tmp):
        os.remove(tmp)
    raise
print(out)
PY
