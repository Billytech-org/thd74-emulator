#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host tests for tools/thd74_import.py, on SYNTHETIC updaters only (tests/fixture_updater.py).

    python3 tests/test_import.py        (or: python3 -m unittest discover -s tests)

Nothing here needs QEMU or any vendor file; the first boot is tested with a stand-in "QEMU" that writes a
settings store header into the image and quits when told to.
"""
import argparse
import json
import os
import struct
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parent / "tools"))
import fixture_updater as F  # noqa: E402
import thd74_import as T  # noqa: E402

FAKE_QEMU = r'''#!/usr/bin/env python3
import sys, time
f = [a.split("file=", 1)[1] for a in sys.argv if a.startswith("if=pflash")][0]
typ = int(sys.argv[0].rsplit("_", 1)[1].split(".")[0])
b = bytearray(open(f, "rb").read())
b[0xA0000:0xA0002] = bytes([0x80, 0x3F])          # bank 0 header
b[0xA0008:0xA000A] = bytes([0x3F, 0x00])          # slot 0 = current chunk 0
b[0xA0400] = typ                                  # store byte 0: model type
open(f, "r+b").write(b)
for line in sys.stdin:
    if line.strip() == "quit":
        break
'''


def args(**kw):
    d = dict(updater=None, data=None, name=None, label=None, stock=None, manifest=None, qemu=None, no_boot=True,
             timeout=30)
    d.update(kw)
    return argparse.Namespace(**d)


class ImportTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.dir = Path(cls.tmp.name)
        cls.stock = F.stock_segments()
        cls.stock_exe = cls.write("stock.exe", F.build(cls.stock))
        import hashlib
        cls.saved = (T.STOCK_SHA256, T.STOCK_ASSEMBLED)
        T.STOCK_SHA256 = hashlib.sha256(cls.stock_exe.read_bytes()).hexdigest()
        T.STOCK_ASSEMBLED = hashlib.sha256(T.Updater(cls.stock_exe.read_bytes()).assemble()).hexdigest()

    @classmethod
    def tearDownClass(cls):
        T.STOCK_SHA256, T.STOCK_ASSEMBLED = cls.saved
        cls.tmp.cleanup()

    @classmethod
    def write(cls, name, data):
        p = cls.dir / name
        p.write_bytes(data)
        return p

    def data(self, sub):
        d = self.dir / sub
        d.mkdir(exist_ok=True)
        return d

    def run_import(self, exe, data, **kw):
        return T.import_updater(args(updater=str(exe), data=str(data), **kw), log=lambda *_: None)

    def refused(self, exe, data, words, **kw):
        with self.assertRaises(T.Refused) as cm:
            self.run_import(exe, data, **kw)
        self.assertIn(words, str(cm.exception))

    # ------------------------------------------------------------------------------------------- decoding
    def test_decode_layout(self):
        u = T.Updater(self.stock_exe.read_bytes())
        u.check()
        self.assertEqual(u.version(), "V1.11.000")
        self.assertEqual([s["sa"] for s in u.segs], [x[0] for x in T.LAYOUT])
        for sa, data in self.stock.items():
            self.assertEqual(u.by_sa[sa]["data"][:len(data)], data, hex(sa))

    def test_assemble_places_segments_and_final_writes(self):
        flash = T.Updater(self.stock_exe.read_bytes()).assemble()
        self.assertEqual(len(flash), 32 << 20)
        self.assertEqual(flash[:0x200000], b"\xff" * 0x200000)          # boot program and settings untouched
        self.assertEqual(flash[0x200040:0x200060], self.stock[T.BANNER])  # banner from the updater itself
        fc = int(T.Updater(self.stock_exe.read_bytes()).glob["FC"], 16)
        self.assertEqual(flash[0x200062:0x200064], struct.pack("<H", fc))
        self.assertEqual(flash[0xE00000:0xF00000], self.stock[T.DSP])
        self.assertEqual(flash[0x1500000:0x15C0000], self.stock[T.FONT])

    def test_segments_of_roundtrip(self):
        s = T.segments_of(T.Updater(self.stock_exe.read_bytes()).assemble())
        for sa in (T.FW, T.IMG, T.DSP, T.DATA, T.FONT, T.BANNER):
            self.assertEqual(s[sa][:len(self.stock[sa])], self.stock[sa], hex(sa))

    # ----------------------------------------------------------------------------------------- stock mode
    def test_stock_import(self):
        d = self.data("stock_ok")
        out = self.run_import(self.stock_exe, d)
        meta = json.loads((out / "image.json").read_text())
        self.assertEqual((meta["mode"], meta["name"]), ("stock", "stock"))
        self.assertEqual(len((out / "assembled.bin").read_bytes()), 32 << 20)
        self.assertFalse((out / "ready.bin").exists())                 # --no-boot
        self.assertEqual(T.list_images(d), [])                          # not listed before its first boot

    def test_refuse_not_an_updater(self):
        self.refused(self.write("junk.exe", b"MZ" + bytes(1000)), self.data("junk"), "not a TH-D74 firmware updater")
        self.refused(self.write("nomark.exe", F.build(self.stock, marker=False)), self.data("junk"),
                     "not a TH-D74 firmware updater")

    def test_refuse_other_version(self):
        exe = self.write("v112.exe", F.build(self.stock, version="V1.12.000"))
        self.refused(exe, self.data("v112"), "only V1.11 is supported")

    def test_refuse_broken_check(self):
        self.refused(self.write("fc.exe", F.build(self.stock, break_fc=True)), self.data("fc"), "final check value")

    def test_refuse_unknown_without_stock(self):
        exe = self.write("frank_nostock.exe", F.build(F.frank_segments(self.stock)))
        self.refused(exe, self.data("nostock"), "import the stock updater first")

    # ---------------------------------------------------------------------------------------- frank mode
    def stocked(self, sub):
        d = self.data(sub)
        self.run_import(self.stock_exe, d)
        return d

    def test_frank_import(self):
        d = self.stocked("frank_ok")
        exe = self.write("frank.exe", F.build(F.frank_segments(self.stock)))
        out = self.run_import(exe, d)
        meta = json.loads((out / "image.json").read_text())
        self.assertEqual((meta["mode"], meta["name"], meta["label"]), ("frank", "frank", "Frank Mode"))
        self.assertEqual(meta["patch"]["fw_sites"], 3)
        self.assertGreater(meta["patch"]["dsp_bytes"], 0x400)
        self.assertTrue(0 < meta["patch"]["img_bytes"] <= 0x40)

    def test_frank_with_stock_exe(self):
        exe = self.write("frank2.exe", F.build(F.frank_segments(self.stock)))
        out = self.run_import(exe, self.data("frank_stockarg"), stock=str(self.stock_exe), name="custom",
                              label="My build")
        meta = json.loads((out / "image.json").read_text())
        self.assertEqual((meta["mode"], meta["name"], meta["label"]), ("custom", "custom", "My build"))

    def test_identical_content_refused(self):
        d = self.stocked("same")
        # same content, different file (extra bytes after the resource): not the stock hash
        exe = self.write("same.exe", F.build(self.stock) + b"x")
        self.refused(exe, d, "identical in content to stock")

    def bad(self, sub, segs, words, **kw):
        d = self.stocked(sub)
        self.refused(self.write(sub + ".exe", F.build(segs)), d, words, **kw)

    def test_refuse_dsp_outside_windows(self):
        s = F.patch(F.frank_segments(self.stock), T.DSP, 0x10, b"\x00\x01")
        self.bad("dsp_out", s, "neither a FrankenVerter stub nor its module window")

    def test_refuse_dsp_module_over_code(self):
        s = F.patch(self.stock, T.DSP, F.dsp_off(T.DSP_MODULE[0] + 0x3000), b"\x01")   # stock there is 0xFF
        self.bad("dsp_nz", s, "module window was not empty")

    def test_refuse_fw_header(self):
        self.bad("fw_hdr", F.patch(self.stock, T.FW, 0x80, b"\x00"), "inside its header")

    def test_refuse_fw_long_run(self):
        self.bad("fw_long", F.patch(self.stock, T.FW, 0x4000, b"\x00" * 16), "a hook site is at most")

    def test_refuse_fw_code_space_overwrite(self):
        s = F.patch(self.stock, T.FW, T.FW_CODE_SPACE[0] - T.FW_DDR + 0x8000, b"\x20")   # stock has 0x10 there
        self.bad("fw_cs", s, "not erased")

    def test_refuse_font_changed(self):
        self.bad("font", F.patch(F.frank_segments(self.stock), T.FONT, 0, b"\x00"), "FONT DATA differs")

    def test_refuse_img_outside_splash(self):
        self.bad("img", F.patch(self.stock, T.IMG, 0x30 + 4 * 848 + 0x30, b"\x01\x02"), "outside picture 592")

    def test_manifest_narrows_fw(self):
        man = self.dir / "patch.json"
        man.write_text(json.dumps({"sites": [{"addr": f"0x{T.FW_DDR + 0x1000:X}", "stock": "00" * 4},
                                             {"addr": f"0x{T.FW_DDR + 0x2002:X}", "stock": "00" * 4}],
                                   "code_space": [[f"0x{T.FW_CODE_SPACE[0]:X}", "0x2000"]]}))
        self.bad("man", F.frank_segments(self.stock), "outside the manifest's sites", manifest=str(man))
        man.write_text(json.dumps({"sites": [{"addr": f"0x{T.FW_DDR + a:X}", "stock": "00" * 4}
                                             for a in (0x1000, 0x2002, 0x3000)],
                                   "code_space": [[f"0x{T.FW_CODE_SPACE[0]:X}", "0x2000"]]}))
        d = self.stocked("man_ok")
        self.run_import(self.write("man_ok.exe", F.build(F.frank_segments(self.stock))), d, manifest=str(man))

    # ---------------------------------------------------------------------------------------- first boot
    @unittest.skipIf(os.name == "nt", "the stand-in QEMU is a script with a #! line")
    def test_first_boot(self):
        for typ, ok in ((4, True), (9, False)):
            d = self.stocked(f"boot{typ}")
            q = self.dir / f"fakeqemu_{typ}.py"
            q.write_text(FAKE_QEMU)
            q.chmod(0o755)
            src = d / "images/stock/assembled.bin"
            dst = d / "images/stock/ready.bin"
            r = T.first_boot(src, dst, str(q), timeout=8, settle=1, min_secs=1, log=lambda *_: None)
            self.assertEqual(r["ok"], ok, r)
            self.assertEqual(dst.exists(), ok)
            self.assertFalse(dst.with_name("ready.bin.boot").exists())
            if ok:
                self.assertEqual(T.store_state(dst.read_bytes()), (4, 1))

    def test_list_images_order_and_labels(self):
        d = self.data("list")
        for name, label in (("custom", "Custom build"), ("frank", "Frank Mode"), ("stock", "Stock firmware")):
            p = d / "images" / name
            p.mkdir(parents=True)
            (p / "ready.bin").write_bytes(b"x")
            (p / "image.json").write_text(json.dumps({"label": label, "first_boot": {"ok": True}}))
        (d / "images/notyet").mkdir()
        (d / "images/notyet/image.json").write_text(json.dumps({"label": "x", "first_boot": {"ok": False}}))
        self.assertEqual([(n, l) for n, l, _ in T.list_images(d)],
                         [("stock", "Stock firmware"), ("frank", "Frank Mode"), ("custom", "Custom build")])


if __name__ == "__main__":
    unittest.main(verbosity=1)
