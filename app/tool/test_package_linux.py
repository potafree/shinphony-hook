#!/usr/bin/env python3
"""python3 tool/test_package_linux.py: the Linux release zip (tool/package_linux.sh)."""
import hashlib
import json
import os
import stat
import struct
import subprocess
import sys
import tempfile
import unittest
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
SCRIPT = os.path.join(HERE, 'package_linux.sh')


def elf(machine=0x3E):
    h = bytearray(64)
    h[:4] = b'\x7fELF'
    h[4], h[5], h[6] = 2, 1, 1
    struct.pack_into('<HH', h, 16, 3, machine)
    return bytes(h)


def bundle(version='{"app_name":"shinphony_hook_app","version":"0.1.0","build_number":"4"}', machine=0x3E):
    d = os.path.join(tempfile.mkdtemp(), 'bundle')
    files = {
        'shinphony_hook_app': (elf(machine), 0o755),
        'lib/libflutter_linux_gtk.so': (elf(machine), 0o644),
        'lib/libapp.so': (elf(machine), 0o644),
        'data/icudtl.dat': (b'icu', 0o644),
        'data/flutter_assets/version.json': (version.encode(), 0o644),
        'data/flutter_assets/assets/icon/app_icon_256.png': (b'png', 0o600),
    }
    for name, (body, mode) in files.items():
        p = os.path.join(d, name)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, 'wb') as f:
            f.write(body)
        os.chmod(p, mode)
    return d


def run(*args):
    # The fake ELF images are not loadable: no ldd for them.
    env = dict(os.environ, PACKAGE_LINUX_SKIP_LDD='1')
    return subprocess.run(['sh', SCRIPT, *args], capture_output=True, text=True, env=env)


class PackageLinuxTest(unittest.TestCase):
    def test_layout_modes_and_reproducible(self):
        b = bundle()
        out = tempfile.mkdtemp()
        z1, z2 = os.path.join(out, 'a.zip'), os.path.join(out, 'b.zip')
        r = run(b, z1)
        self.assertEqual(r.returncode, 0, r.stderr)
        os.utime(os.path.join(b, 'lib', 'libapp.so'), (1, 1))
        self.assertEqual(run(b, z2).returncode, 0)
        self.assertEqual(hashlib.sha256(open(z1, 'rb').read()).hexdigest(),
                         hashlib.sha256(open(z2, 'rb').read()).hexdigest(), 'same folder, same zip')
        with zipfile.ZipFile(z1) as z:
            names = z.namelist()
            self.assertEqual(names, sorted(names))
            # What the release pin and `app install` look for: one top folder.
            self.assertIn('shinphony-hook-app/shinphony_hook_app', names)
            self.assertIn('shinphony-hook-app/lib/libflutter_linux_gtk.so', names)
            self.assertIn('shinphony-hook-app/data/flutter_assets/version.json', names)
            modes = {i.filename: (i.external_attr >> 16) for i in z.infolist()}
            self.assertEqual(modes['shinphony-hook-app/shinphony_hook_app'], stat.S_IFREG | 0o755)
            self.assertEqual(modes['shinphony-hook-app/data/flutter_assets/assets/icon/app_icon_256.png'], stat.S_IFREG | 0o644)
            self.assertEqual({i.date_time for i in z.infolist()}, {(2000, 1, 1, 0, 0, 0)})

    def test_refuses_an_existing_zip(self):
        b = bundle()
        z = os.path.join(tempfile.mkdtemp(), 'a.zip')
        open(z, 'w').close()
        self.assertNotEqual(run(b, z).returncode, 0)

    def test_refuses_bad_bundles(self):
        cases = {}
        b = bundle()
        os.remove(os.path.join(b, 'lib', 'libflutter_linux_gtk.so'))
        cases['no Flutter library'] = b
        b = bundle()
        os.remove(os.path.join(b, 'data', 'flutter_assets', 'version.json'))
        cases['no version.json'] = b
        cases['no build number'] = bundle(version='{"version":"0.1.0"}')
        cases['arm64 app'] = bundle(machine=0xB7)
        b = bundle()
        os.symlink('libapp.so', os.path.join(b, 'lib', 'link.so'))
        cases['a link'] = b
        b = bundle()
        with open(os.path.join(b, 'shinphony_hook_app'), 'wb') as f:
            f.write(b'#!/bin/sh\n')
        cases['not ELF'] = b
        for name, b in cases.items():
            z = os.path.join(tempfile.mkdtemp(), 'a.zip')
            r = run(b, z)
            self.assertNotEqual(r.returncode, 0, name)
            self.assertIn('package failed', r.stderr, name)
            self.assertFalse(os.path.exists(z), name)

    def test_check_only(self):
        r = run('--check', bundle())
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn('0.1.0+4', r.stdout)
        self.assertEqual(run().returncode, 2)


if __name__ == '__main__':
    unittest.main()
