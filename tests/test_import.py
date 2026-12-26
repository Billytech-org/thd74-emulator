#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host tests for tools/thd74_import.py, on SYNTHETIC updaters only (tests/fixture_updater.py).

    python3 tests/test_import.py        (or: python3 -m unittest discover -s tests)

Nothing here needs QEMU or any vendor file; the first boot is tested with a stand-in "QEMU" that writes a
settings store header into the image and quits when told to.
"""
import argparse
import json
import hashlib
import os
import re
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
             timeout=30, settle=1, min_secs=1)
    d.update(kw)
    return argparse.Namespace(**d)


class ImportTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.dir = Path(cls.tmp.name)
        cls.stock = F.stock_segments()
        cls.stock_exe = cls.write("stock.exe", F.build(cls.stock))
        cls.frank_exe = cls.write("TH-D74_V111_FRANK_TEST.exe", F.build(F.frank_segments(cls.stock)))
        cls.saved = (T.STOCK_SHA256, T.STOCK_ASSEMBLED, T.STOCK_REF)
        flash = T.Updater(cls.stock_exe.read_bytes()).assemble()
        T.STOCK_SHA256 = hashlib.sha256(cls.stock_exe.read_bytes()).hexdigest()
        T.STOCK_ASSEMBLED = hashlib.sha256(flash).hexdigest()
        T.STOCK_REF = T.make_ref(T.segments_of(flash))      # the synthetic stock's hashes

    @classmethod
    def tearDownClass(cls):
        T.STOCK_SHA256, T.STOCK_ASSEMBLED, T.STOCK_REF = cls.saved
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

    def meta(self, exe, data, **kw):
        return json.loads((self.run_import(exe, data, **kw) / "image.json").read_text())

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

    def test_decode_progress(self):
        seen = []
        T.Updater(self.stock_exe.read_bytes(), progress=seen.append)
        self.assertTrue(seen and seen[0] == 0 and all(0 <= f < 1 for f in seen) and seen == sorted(seen), seen)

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

    def test_ref_is_hashes_only(self):
        ref = T.make_ref(T.segments_of(T.Updater(self.stock_exe.read_bytes()).assemble()))
        text = T.format_ref(ref)
        self.assertEqual(eval(text), ref)                                   # --make-ref output is the dict
        self.assertTrue(re.fullmatch(r"[0-9a-f-]+", ref["fw_blocks"]))
        for sa, data in self.stock.items():                                 # no segment bytes in it
            chunk = data[0x100:0x120] if len(data) > 0x120 else data
            self.assertNotIn(chunk.hex(), text, hex(sa))
        self.assertNotIn("banner", ref["seg"])                              # short text: only with DATA

    # ----------------------------------------------------------------------------------------- stock mode
    def test_stock_import(self):
        d = self.data("stock_ok")
        out = self.run_import(self.stock_exe, d)
        meta = json.loads((out / "image.json").read_text())
        self.assertEqual((meta["mode"], meta["name"]), ("stock", "stock"))
        self.assertEqual(len((out / "assembled.bin").read_bytes()), 32 << 20)
        self.assertFalse((out / "ready.bin").exists())                 # --no-boot
        self.assertEqual(T.list_images(d), [])                          # not listed before its first boot

    def test_stock_content_other_file(self):
        # same content in another container (extra bytes after the resource): stock by its segment hashes
        exe = self.write("TH-D74_V111_STOCK_e.exe", F.build(self.stock) + b"x")
        meta = self.meta(exe, self.data("same"))
        self.assertEqual((meta["mode"], meta["name"]), ("stock", "stock"))

    # ----------------------------------------------------------------------------------- invalid / version
    def test_refuse_not_an_updater(self):
        self.refused(self.write("junk.exe", b"MZ" + bytes(1000)), self.data("junk"), "not a TH-D74 firmware updater")
        self.refused(self.write("nomark.exe", F.build(self.stock, marker=False)), self.data("junk"),
                     "not a TH-D74 firmware updater")

    def test_refuse_other_version(self):
        exe = self.write("v112.exe", F.build(self.stock, version="V1.12.000"))
        self.refused(exe, self.data("v112"), "only V1.11 is supported")
        exe = self.write("v110.exe", F.build(F.frank_segments(self.stock), version="V1.10.000"))
        self.refused(exe, self.data("v110"), "firmware V1.10.000")

    def test_refuse_broken_check(self):
        self.refused(self.write("fc.exe", F.build(self.stock, break_fc=True)), self.data("fc"), "final check value")
        self.refused(self.write("fcp.exe", F.build(F.frank_segments(self.stock), break_fc=True)), self.data("fc"),
                     "final check value")

    def test_refuse_cut_short(self):
        exe = F.build(self.stock)
        self.refused(self.write("short.exe", exe[:len(exe) // 2]), self.data("short"), "cut short")

    def test_refuse_bad_record_sum(self):
        exe = bytearray(F.build(F.frank_segments(self.stock)))
        u = T.Updater(bytes(exe))
        # flip one hex digit of a data record in the middle of the stream: its record sum no longer adds up
        res_at = exe.find(T.MARK) + len(T.MARK) + 5
        k = res_at + len(exe[res_at:]) // 3
        while chr(exe[k]) not in "0123456789ABCDEF" or chr(exe[k - 1]) in "\r\n":
            k += 1
        exe[k] = ord("0") if exe[k] != ord("0") else ord("1")
        self.assertTrue(u.segs)
        with self.assertRaises(T.Refused):
            T.Updater(bytes(exe)).check()

    def test_refuse_wrong_layout(self):
        s = dict(self.stock)
        saved = T.LAYOUT
        try:
            T.LAYOUT = [x if x[0] != T.FONT else (T.FONT, 2, 0xB8000, 0xB8000, 0xC0000) for x in saved]
            exe = self.write("layout.exe", F.build(s))
        finally:
            T.LAYOUT = saved
        self.refused(exe, self.data("layout"), "not the TH-D74 V1.11 one")

    # ---------------------------------------------------------------------------------------- frank mode
    def stocked(self, sub):
        d = self.data(sub)
        self.run_import(self.stock_exe, d)
        return d

    def test_frank_first_without_stock(self):
        """the owner's case: a patched updater first, nothing imported yet"""
        d = self.data("frank_first")
        meta = self.meta(self.frank_exe, d)
        self.assertEqual((meta["mode"], meta["name"]), ("frank", "TH-D74_V111_FRANK_TEST"))
        self.assertEqual(meta["label"], "Frank Mode: TH-D74_V111_FRANK_TEST")
        self.assertFalse(meta["patch"]["exact"])
        self.assertEqual(meta["patch"]["outside_windows"], [])
        self.assertEqual(meta["patch"]["fw_blocks_changed"], 3)
        self.assertTrue(meta["patch"]["dsp_changed"] and meta["patch"]["img_changed"])
        # then stock: both are there, stock first
        self.run_import(self.stock_exe, d)
        names = sorted(p.name for p in (d / "images").iterdir())
        self.assertEqual(names, ["TH-D74_V111_FRANK_TEST", "stock"])

    def test_frank_with_stock_imported_is_exact(self):
        d = self.stocked("frank_ok")
        meta = self.meta(self.frank_exe, d)
        self.assertEqual(meta["mode"], "frank")
        self.assertTrue(meta["patch"]["exact"])
        self.assertEqual(meta["patch"]["fw_sites"], 3)
        self.assertGreater(meta["patch"]["dsp_bytes"], 0x400)
        self.assertTrue(0 < meta["patch"]["img_bytes"] <= 0x40)

    def test_frank_with_stock_exe(self):
        meta = self.meta(self.frank_exe, self.data("frank_stockarg"), stock=str(self.stock_exe), name="custom",
                         label="My build")
        self.assertEqual((meta["mode"], meta["name"], meta["label"]), ("frank", "custom", "My build"))
        self.assertTrue(meta["patch"]["exact"])

    def test_zip_as_downloaded(self):
        """Kenwood serves the updater in a .zip: the importer takes the .exe out of it (deflate or stored)"""
        import io
        import zipfile
        for method in (zipfile.ZIP_DEFLATED, zipfile.ZIP_STORED):
            b = io.BytesIO()
            with zipfile.ZipFile(b, "w", method) as z:
                z.writestr("readme.txt", "N0CALL")
                z.writestr("stock.exe", self.stock_exe.read_bytes())
            zp = self.write(f"stock-{method}.zip", b.getvalue())
            meta = self.meta(zp, self.data(f"zip{method}"), name="stock")
            self.assertEqual(meta["mode"], "stock")
        empty = io.BytesIO()
        with zipfile.ZipFile(empty, "w") as z:
            z.writestr("readme.txt", "nothing")
        self.refused(self.write("empty.zip", empty.getvalue()), self.data("zip_empty"), "no updater .exe")

    def test_names(self):
        self.assertEqual(T.name_from_file("TH-D74 V111 (2).exe", "frank"), "TH-D74-V111-2")
        self.assertEqual(T.name_from_file("stock.exe", "frank"), "stock-patched")
        self.assertEqual(T.name_from_file("%%%.exe", "custom"), "custom")
        self.assertFalse(T.valid_name("../x"))

    def test_reimport_replaces_and_delete(self):
        d = self.data("replace")
        out = self.run_import(self.frank_exe, d)
        first = (out / "assembled.bin").read_bytes()
        (out / "ready.bin").write_bytes(b"old")
        s2 = F.patch(F.frank_segments(self.stock), T.FW, 0x4000, b"\x01\x02")
        out2 = self.run_import(self.write("TH-D74_V111_FRANK_TEST.exe", F.build(s2)), d)
        self.assertEqual(out, out2)
        self.assertNotEqual((out / "assembled.bin").read_bytes(), first)
        self.assertFalse((out / "ready.bin").exists())                 # the old first boot is gone
        T.delete_image(out.name, d)
        self.assertFalse(out.exists())
        with self.assertRaises(T.Refused):
            T.delete_image(out.name, d)
        with self.assertRaises(T.Refused):
            T.delete_image("..", d)
        self.frank_exe.write_bytes(F.build(F.frank_segments(self.stock)))

    # ---------------------------------------- outside FrankenVerter's windows: imported as "custom", with why
    def custom(self, sub, segs, words, stock=True):
        """a structurally valid updater with a change outside the windows: imported as custom, never refused"""
        d = self.stocked(sub) if stock else self.data(sub)
        meta = self.meta(self.write(sub + ".exe", F.build(segs)), d)
        self.assertEqual(meta["mode"], "custom", meta["patch"])
        self.assertIn(words, " ".join(meta["patch"]["outside_windows"]))
        self.assertTrue(meta["label"].startswith("Modified V1.11"))
        return meta

    def test_custom_dsp_outside_windows(self):
        s = F.patch(F.frank_segments(self.stock), T.DSP, 0x10, b"\x00\x01")
        self.custom("dsp_out", s, "neither a FrankenVerter stub nor its module window")
        self.custom("dsp_out_ns", s, "DSP program differs from stock outside", stock=False)

    def test_custom_fw_header(self):
        s = F.patch(self.stock, T.FW, 0x80, b"\x00")
        self.custom("fw_hdr", s, "inside its header")
        self.custom("fw_hdr_ns", s, "its header differs", stock=False)

    def test_custom_fw_long_run(self):
        s = F.patch(self.stock, T.FW, 0x4000, b"\x00" * 16)
        self.custom("fw_long", s, "a hook site is at most")
        # without stock bytes a 16-byte run inside one block looks like a hook site (a known limit)
        meta = self.meta(self.write("fw_long_ns.exe", F.build(s)), self.data("fw_long_ns"))
        self.assertEqual(meta["mode"], "frank")

    def test_custom_font_data_banner(self):
        self.custom("font", F.patch(F.frank_segments(self.stock), T.FONT, 0, b"\x00"), "FONT DATA differs")
        self.custom("font_ns", F.patch(F.frank_segments(self.stock), T.FONT, 0, b"\x00"), "FONT DATA differs",
                    stock=False)
        self.custom("data_ns", F.patch(self.stock, T.DATA, 5, b"\x00"), "DATA differs", stock=False)
        self.custom("banner_ns", F.patch(self.stock, T.BANNER, 0, b"X"), "final banner differs", stock=False)

    def test_custom_img(self):
        self.custom("img", F.patch(self.stock, T.IMG, 0x30 + 4 * 848 + 0x30, b"\x01\x02"), "outside picture 592")
        self.custom("img_ns", F.patch(self.stock, T.IMG, 0x30 + 4 * 848 + 0x30, b"\x01\x02"), "outside picture 592",
                    stock=False)
        lo = struct.unpack_from("<I", self.stock[T.IMG], 0x30 + 4 * T.IMG_SPLASH)[0]
        self.custom("img_png_ns", F.patch(self.stock, T.IMG, lo, b"GIF89a"), "is not a PNG", stock=False)
        self.custom("img_size_ns", F.patch(self.stock, T.IMG, lo + 16, struct.pack(">II", 1, 1)),
                    "stock width and height", stock=False)

    def test_block_limit(self):
        n = T.segments_of(T.Updater(self.stock_exe.read_bytes()).assemble())
        ref = dict(T.STOCK_REF, fw_blocks="0" * T.BLOCK_HEX * (T.FW_CODE_OFF // T.BLOCK))   # every block "changed"
        probs, out = T.check_by_hash({**n, T.FW: n[T.FW][:-1] + b"\x00"}, ref)
        self.assertEqual(out["fw_blocks_changed"], T.FW_CODE_OFF // T.BLOCK)
        self.assertTrue(any("blocks of its code differ" in p for p in probs), probs)

    def test_check_dsp_and_fw_exact(self):
        stock = bytes(0x100) + b"\xff" * 0x100
        new = bytes(0x100) + b"\x01" + b"\xff" * 0xFF
        with self.assertRaises(T.Refused):
            T.check_dsp(b"\xff" * len(stock), new)                     # module window not empty in that stock
        fw = bytearray(b"\xff" * 0x280000)
        fw[T.FW_CODE_OFF + 8] = 0x10                                   # a stock byte inside the code space
        nfw = bytearray(fw)
        nfw[T.FW_CODE_OFF + 8] = 0x20
        with self.assertRaises(T.Refused) as cm:
            T.check_fw(bytes(fw), bytes(nfw))
        self.assertIn("not erased", str(cm.exception))

    def test_manifest_narrows_fw(self):
        man = self.dir / "patch.json"
        man.write_text(json.dumps({"sites": [{"addr": f"0x{T.FW_DDR + 0x1000:X}", "stock": "00" * 4},
                                             {"addr": f"0x{T.FW_DDR + 0x2002:X}", "stock": "00" * 4}],
                                   "code_space": [[f"0x{T.FW_CODE_SPACE[0]:X}", "0x2000"]]}))
        self.refused(self.frank_exe, self.stocked("man"), "outside the manifest's sites", manifest=str(man))
        self.refused(self.frank_exe, self.data("man_ns"), "--manifest needs the stock reference", manifest=str(man))
        man.write_text(json.dumps({"sites": [{"addr": f"0x{T.FW_DDR + a:X}", "stock": "00" * 4}
                                             for a in (0x1000, 0x2002, 0x3000)],
                                   "code_space": [[f"0x{T.FW_CODE_SPACE[0]:X}", "0x2000"]]}))
        self.assertEqual(self.meta(self.frank_exe, self.stocked("man_ok"), manifest=str(man))["mode"], "frank")

    # ------------------------------------------------------------------------------------------- progress
    @unittest.skipIf(os.name == "nt", "the stand-in QEMU is a script with a #! line")
    def test_progress_steps_and_boot(self):
        q = self.dir / "fakeqemu_4.py"
        q.write_text(FAKE_QEMU)
        q.chmod(0o755)
        seen = []
        d = T.import_updater(args(updater=str(self.frank_exe), data=str(self.data("prog")), qemu=str(q),
                                  no_boot=False), log=lambda *_: None, progress=lambda k, **i: seen.append((k, i)))
        steps = [k for k, _ in seen]
        order = [k for i, k in enumerate(steps) if i == 0 or steps[i - 1] != k]
        self.assertEqual(order, ["check", "decode", "build", "boot", "ready"])
        self.assertTrue(any(i.get("kind") == "frank" for k, i in seen if k == "build"), seen)
        self.assertTrue(any(i.get("seconds", 0) >= 2 for k, i in seen if k == "boot"))
        self.assertEqual(T.list_images(self.dir / "prog")[0][:2], (d.name, "Frank Mode: TH-D74_V111_FRANK_TEST"))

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
