#!/usr/bin/env python3
#
# Copyright The Overlaybd Authors
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#

import gzip
import hashlib
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile
import unittest


def snapshot(path):
    st = path.stat()
    return st.st_dev, st.st_ino, st.st_nlink, path.read_bytes()


def digest(path):
    return hashlib.sha256(path.read_bytes()).digest()


class TurboOCIApply(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="turbooci_cfg_")
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.service = self.root / "service.json"
        cache = self.root / "cache"
        cache.mkdir()
        self.service.write_text(json.dumps({
            "logPath": "", "cacheType": "file", "cacheDir": str(cache),
            "registryCacheDir": str(cache), "enableAudit": False,
            "gzipCacheConfig": {"enable": False}, "audit": False,
            "download": {"enable": False}, "p2pConfig": {"enable": False},
            "exporterConfig": {"enable": False, "port": 9863}, "ioEngine": 0,
        }))
        self.a = self.root / "gzip.meta"
        self.b = self.root / "other.meta"
        self.sym = self.root / "sym"
        self.data = self.root / "upper.data"
        self.index = self.root / "upper.index"
        self.layer = self.root / "single.tar.gz"
        buf = io.BytesIO()
        with tarfile.open(fileobj=buf, mode="w", format=tarfile.USTAR_FORMAT) as tar:
            for name, byte in (("one.bin", b"1"), ("two.bin", b"2")):
                info = tarfile.TarInfo(name)
                info.size = 8192
                tar.addfile(info, io.BytesIO(byte * info.size))
                if name == "one.bin":
                    self.split = buf.tell()
        self.archive = buf.getvalue()
        self.layer.write_bytes(gzip.compress(self.archive))

    def create(self, turbo=True):
        flags = ["--turboOCI"] if turbo else []
        subprocess.run([CREATE, *flags, self.data, self.index, "1"],
                       cwd=self.root, check=True)

    def apply(self, mode, dest, upper=None, lower=None, active=True, reject=False):
        if mode == "export":
            args = ["--export", self.layer, self.root / "headers"]
        else:
            cfg = self.root / "image.json"
            cfg.write_text(json.dumps({
                "upper": {"data": str(self.data), "index": str(self.index),
                          "target": str(self.layer) if active else "",
                          "gzipIndex": str(upper) if upper else ""},
                "lowers": [{"file": str(self.root / "missing"), "gzipIndex": str(lower)}]
                          if lower else [],
            }))
            flags = ["--mkfs"] if mode == "ext4" else ["--fstype", "erofs"]
            args = flags + [self.layer, cfg]
        result = subprocess.run([APPLY, "--service_config_path", self.service,
                                 "--gz_index_path", dest] + args, cwd=self.root,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                universal_newlines=True)
        output = result.stdout + result.stderr
        if reject:
            self.assertGreater(result.returncode, 0, output)
        else:
            self.assertEqual(result.returncode, 0, output)
            self.assertGreater(dest.stat().st_size, 0)
        self.assertEqual(list(self.root.rglob(".gzindex.*")), [], output)
        return result

    def check_alias(self, upper, lower=None, dest=None):
        self.create()
        self.a.write_bytes(b"original index")
        third = self.root / "third.meta"
        os.link(self.a, self.b)
        os.link(self.a, third)
        self.assertEqual(self.a.stat().st_nlink, 3)
        before = {p: snapshot(p) for p in (self.a, self.b, third, self.data, self.index)}
        dest = dest or self.a
        result = self.apply("ext4", dest, upper, lower, reject=True)
        self.assertIn("configured gzipIndex '{}' and --gz_index_path '{}' are hard-link "
                      "aliases of the same inode".format(lower or upper, dest), result.stderr)
        for path, state in before.items():
            self.assertEqual(snapshot(path), state, str(path))

    def test_upper_alias(self):
        self.check_alias(self.b)

    def test_lower_alias_before_image_open(self):
        self.check_alias(None, self.b)

    def test_lower_alias_overrides_upper_prebuild(self):
        self.check_alias(self.a, self.b)

    def test_symlink_to_alias(self):
        self.sym.symlink_to(self.b)
        self.check_alias(self.sym)

    def test_destination_symlink_to_alias(self):
        self.sym.symlink_to(self.a)
        self.check_alias(self.b, dest=self.sym)

    def reference(self):
        ref = self.root / "reference.meta"
        self.apply("export", ref)
        return ref

    def check_prebuild(self, upper):
        ref = self.reference()
        self.create()
        self.apply("ext4", self.a, upper)
        self.assertEqual(digest(self.a), digest(ref))

    def test_same_path(self):
        self.check_prebuild(self.a)

    def check_symlink(self):
        self.sym.symlink_to(self.a)
        self.check_prebuild(self.sym)
        self.assertTrue(self.sym.is_symlink())

    def test_dangling_symlink(self):
        self.check_symlink()

    def test_existing_symlink(self):
        self.a.write_bytes(b"old")
        self.check_symlink()

    def test_independent_index(self):
        self.apply("export", self.b)
        self.a.write_bytes(b"old")
        self.assertFalse(self.a.samefile(self.b))
        before = snapshot(self.b)
        self.create()
        self.apply("ext4", self.a, self.b)
        self.assertEqual(snapshot(self.b), before)
        self.assertEqual(digest(self.a), digest(self.b))

    def test_inactive_upper(self):
        self.a.write_bytes(b"old")
        os.link(self.a, self.b)
        # An empty target selects a regular LSMT upper without remote data mappings.
        self.layer.write_bytes(gzip.compress(bytes(10240)))
        self.create(turbo=False)
        self.apply("ext4", self.a, self.b, active=False)
        self.assertEqual(self.b.read_bytes(), b"old")
        self.assertEqual(digest(self.a), digest(self.reference()))

    def test_single_member(self):
        ref = self.reference()
        for mode in ("ext4", "erofs"):
            self.data = self.root / (mode + ".data")
            self.index = self.root / (mode + ".index")
            self.create()
            dest = self.root / (mode + ".meta")
            self.apply(mode, dest)
            self.assertEqual(digest(dest), digest(ref))

    def check_multi(self, mode, eof=False):
        split = -1024 if eof else self.split
        self.layer = self.root / ("multi_eof_pad.tar.gz" if eof else "multi_split.tar.gz")
        self.layer.write_bytes(gzip.compress(self.archive[:split]) +
                               gzip.compress(self.archive[split:]))
        if mode != "export":
            self.create()
        self.a.write_bytes(b"preserve this index")
        before = snapshot(self.a)
        self.apply(mode, self.a, reject=True)
        self.assertEqual(snapshot(self.a), before)

    def test_split_export(self):
        self.check_multi("export")

    def test_split_ext4(self):
        self.check_multi("ext4")

    def test_split_erofs(self):
        self.check_multi("erofs")

    def test_eof_export(self):
        self.check_multi("export", eof=True)

    def test_eof_ext4(self):
        self.check_multi("ext4", eof=True)


if __name__ == "__main__":
    APPLY, CREATE = map(os.path.abspath, sys.argv[1:])
    unittest.main(argv=sys.argv[:1], verbosity=2)
