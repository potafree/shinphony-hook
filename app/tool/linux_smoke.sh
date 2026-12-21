#!/bin/sh
# Headless Linux smoke run of the built app (CI): a session bus with a
# StatusNotifierWatcher (tool/sni_watcher.py), a virtual display, a fake Hook
# CLI and a temporary state dir. Passes when the app is still running after
# 15 s with --background, its tray item registered with an icon and a menu,
# and the linked screen host (native/screen-host-linux) wrote its status
# (<state>/screen-host/status.json, owner-only) for this app's process.
#   sh tool/linux_smoke.sh build/linux/x64/release/bundle/shinphony_hook_app
set -eu
app=$1
here=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d)
mkdir -m 700 "$work/state"
cat > "$work/run.sh" <<RUN
#!/bin/sh
python3 "$here/sni_watcher.py" "$work/tray.json" > "$work/watcher.log" 2>&1 &
sleep 1
SHINPHONY_HOOK_CLI="$here/fake_hook.sh" xvfb-run -a timeout 15 "$app" --background --state-dir "$work/state" > "$work/app.log" 2>&1
echo \$? > "$work/code"
RUN
dbus-run-session -- sh "$work/run.sh" || true
echo "--- app"; cat "$work/app.log"; echo "--- watcher"; cat "$work/watcher.log"
code=$(cat "$work/code")
if [ "$code" != 124 ]; then echo "FAIL: app exited with $code before 15 s"; exit 1; fi
python3 - "$work/tray.json" <<'PY'
import json, sys
try:
    t = json.load(open(sys.argv[1]))
except (OSError, ValueError):
    sys.exit('FAIL: no tray item registered')
if 'error' in t:
    sys.exit('FAIL: tray item not readable: ' + t['error'])
if not (t.get('IconPixmapSizes') or t.get('IconName')):
    sys.exit('FAIL: tray item has no icon')
if not t.get('Menu') or t['Menu'] == '/':
    sys.exit('FAIL: tray item has no menu')
print('OK: tray item', t)
PY
python3 - "$work/state/screen-host/status.json" <<'PY'
import json, os, stat, sys
path = sys.argv[1]
try:
    st = os.lstat(path)
    s = json.load(open(path))
except (OSError, ValueError) as e:
    sys.exit(f'FAIL: the screen host wrote no status: {e}')
if not stat.S_ISREG(st.st_mode) or st.st_mode & 0o077:
    sys.exit(f'FAIL: status.json is not an owner-only file ({oct(st.st_mode)})')
if s.get('v') != 1 or not isinstance(s.get('pid'), int) or s['pid'] <= 0 or not s.get('startedAt'):
    sys.exit(f'FAIL: status.json is not the host status: {s}')
print('OK: screen host status', s)
PY
