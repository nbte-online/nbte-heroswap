#!/usr/bin/env python3
"""Host test for heroswap: builds it natively, runs install/status/restore against a fake HMI tree + stick."""
import os, shutil, struct, subprocess, sys, tempfile, unittest, zlib

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, "..", "src", "heroswap.c")
SDK = os.path.join(HERE, "..", "vendor", "nbte", "c")
sys.path.insert(0, os.path.join(HERE, "..", "vendor"))

from nbte import labels                                                     # noqa: E402


def png(w, h, ctype=6, seed=0):
    ch = {6: 4, 4: 2, 2: 3}[ctype]
    raw = b"".join(b"\0" + bytes(((x + y + seed) & 255) for x in range(w * ch)) for y in range(h))
    def chunk(t, d):
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, ctype, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b""))


class HeroSwapTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.bin_dir = tempfile.mkdtemp(prefix="hs-bin-")
        cls.exe = os.path.join(cls.bin_dir, "heroswap")
        subprocess.check_call(["cc", "-std=c11", "-D_DEFAULT_SOURCE", "-D_DARWIN_C_SOURCE", "-Wall", "-Wextra",
                               "-Werror", "-I", SDK, SRC, "-o", cls.exe])

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.bin_dir)

    def setUp(self):
        self.t = tempfile.mkdtemp(prefix="hs-")
        self.root = os.path.join(self.t, "ro")
        self.state = os.path.join(self.t, "state")
        self.usb = os.path.join(self.t, "usb")
        self.stock = {}
        for brand, theme in (("bmw", "id6l"), ("bmw", "id6d"), ("mini", "id6l")):
            for ch, name in (("f36", "id6hero_f36.png"), ("g30", "id6_main_g30_hero.png")):
                d = os.path.join(self.root, brand, theme, "assetDB/Domains/Main/Heroes", "hero_myvehicle_" + ch)
                os.makedirs(d)
                data = png(378, 243, seed=100 + len(self.stock))     # fixed, and apart from the seeds of the tests
                open(os.path.join(d, name), "wb").write(data)
                open(os.path.join(d, "widget.pbw"), "wb").write(b"pbw:" + name.encode())
                self.stock[os.path.join(d, name)] = data
        os.makedirs(os.path.join(self.usb, "NBTHero"))
        self.inbox = os.path.join(self.t, "Plugins", "HeroImage")     # the website's package (via Deck)
        os.makedirs(self.inbox)

    def tearDown(self):
        shutil.rmtree(self.t)

    def run_hs(self, *args):
        env = dict(os.environ, HEROSWAP_MOUNT_RW="true", HEROSWAP_MOUNT_RO="true")
        p = subprocess.run([self.exe, *args, "--root", self.root, "--state", self.state, "--usb", self.usb,
                            "--inbox", self.inbox],
                           capture_output=True, text=True, env=env)
        ui = open(os.path.join(self.state, "ui.txt")).read()
        if labels.available():
            for line in ui.splitlines():
                self.assertTrue(labels.fits(line), "clipped on the iDrive screen: %r" % line)
        return p.returncode, p.stdout + p.stderr, ui

    def heroes(self, ch):
        return {p: open(p, "rb").read() for p in self.stock if "hero_myvehicle_" + ch in p}

    def test_install_backup_restore_cycle(self):
        new = png(378, 243, seed=99)
        open(os.path.join(self.usb, "NBTHero", "hero_F36.png"), "wb").write(new)
        rc, out, ui = self.run_hs("install")
        self.assertEqual(rc, 0, out)
        self.assertIn("Installed F36 (3 files)", ui)
        self.assertIn("Reboot HU", ui)
        for p, d in self.heroes("f36").items():
            self.assertEqual(d, new)
        for p, d in self.heroes("g30").items():
            self.assertEqual(d, self.stock[p])                     # untouched
        # backups on HU and stick, with manifests
        for base in (os.path.join(self.state, "stock"), os.path.join(self.usb, "NBTHero", "backup")):
            lines = open(os.path.join(base, "stock.txt")).read().splitlines()
            self.assertEqual(len(lines), 3)
            self.assertEqual(open(os.path.join(base, "bmw_id6l_F36__id6hero_f36.png"), "rb").read(),
                             self.stock[[p for p in self.stock if "bmw/id6l" in p and "f36" in p][0]])
        self.assertTrue(os.path.exists(os.path.join(self.usb, "NBTHero", "heroswap.log")))
        # status
        rc, out, ui = self.run_hs("status")
        self.assertIn("Custom hero: F36", ui)
        # install a second picture: stock backup must NOT be overwritten with the custom one
        new2 = png(378, 243, seed=7)
        open(os.path.join(self.usb, "NBTHero", "hero_F36.png"), "wb").write(new2)
        rc, out, ui = self.run_hs("install")
        self.assertEqual(rc, 0, out)
        # restore
        rc, out, ui = self.run_hs("restore")
        self.assertEqual(rc, 0, out)
        self.assertIn("Stock picture restored (3 files)", ui)
        for p, d in self.heroes("f36").items():
            self.assertEqual(d, self.stock[p])
        rc, out, ui = self.run_hs("restore")
        self.assertIn("Already stock", ui)
        rc, out, ui = self.run_hs("status")
        self.assertIn("All heroes are stock", ui)
        leftovers = [f for dp, _, fs in os.walk(self.root) for f in fs if f.endswith(".hs_tmp")]
        self.assertEqual(leftovers, [])

    def test_manifest_crc_parsed_unsigned(self):
        # QNX/ARM long is 32 bit: strtol saturates CRCs >= 0x80000000 to 7fffffff and restore calls the backup damaged
        src = open(os.path.join(os.path.dirname(__file__), "..", "src", "heroswap.c")).read()
        self.assertIn("parse_hex32(crc)", src)
        self.assertNotIn("strtol(crc, 0, 16)", src)

    def test_restore_from_stick_when_hu_backup_lost(self):
        open(os.path.join(self.usb, "NBTHero", "hero_g30.png"), "wb").write(png(378, 243, seed=5))
        self.assertEqual(self.run_hs("install")[0], 0)
        shutil.rmtree(os.path.join(self.state, "stock"))           # e.g. /var wiped by a software update
        rc, out, ui = self.run_hs("restore")
        self.assertEqual(rc, 0, out)
        for p, d in self.heroes("g30").items():
            self.assertEqual(d, self.stock[p])

    def test_hero_all_and_specific_wins(self):
        a, f = png(378, 243, seed=1), png(378, 243, seed=2)
        open(os.path.join(self.usb, "NBTHero", "hero_ALL.png"), "wb").write(a)
        open(os.path.join(self.usb, "NBTHero", "hero_f36.png"), "wb").write(f)
        rc, out, ui = self.run_hs("install")
        self.assertEqual(rc, 0, out)
        for p, d in self.heroes("f36").items():
            self.assertEqual(d, f)
        for p, d in self.heroes("g30").items():
            self.assertEqual(d, a)

    def test_rejects_bad_pictures(self):
        nb = os.path.join(self.usb, "NBTHero")
        open(os.path.join(nb, "hero_F36.png"), "wb").write(png(400, 243))
        rc, out, ui = self.run_hs("install")
        self.assertEqual(rc, 1)
        self.assertIn("F36: size 400x243, need 378x243", ui)
        open(os.path.join(nb, "hero_F36.png"), "wb").write(png(378, 243, ctype=2))
        rc, out, ui = self.run_hs("install")
        self.assertIn("no alpha", ui)
        open(os.path.join(nb, "hero_F36.png"), "wb").write(png(378, 243)[:-12])
        rc, out, ui = self.run_hs("install")
        self.assertIn("truncated", ui)
        open(os.path.join(nb, "hero_F36.png"), "wb").write(png(378, 243))
        os.rename(os.path.join(nb, "hero_F36.png"), os.path.join(nb, "hero_E90.png"))
        rc, out, ui = self.run_hs("install")
        self.assertIn("No chassis E90 on this HU", ui)
        for p, d in self.stock.items():
            self.assertEqual(open(p, "rb").read(), d)
        self.assertFalse(os.path.exists(os.path.join(self.state, "stock", "stock.txt")))

    def test_dry_run_writes_nothing(self):
        open(os.path.join(self.usb, "NBTHero", "hero_F36.png"), "wb").write(png(378, 243, seed=3))
        rc, out, ui = self.run_hs("install", "--dry-run")
        self.assertEqual(rc, 0, out)
        self.assertIn("[dry-run] Installed F36", ui)
        for p, d in self.stock.items():
            self.assertEqual(open(p, "rb").read(), d)
        self.assertFalse(os.path.exists(os.path.join(self.usb, "NBTHero", "backup", "stock.txt")))

    def test_read_only_stick_backs_up_on_hu_only(self):
        nb = os.path.join(self.usb, "NBTHero")
        new = png(378, 243, seed=42)
        open(os.path.join(nb, "hero_F36.png"), "wb").write(new)
        os.chmod(nb, 0o555)                                         # stick mounted read-only (as in the emulator)
        try:
            rc, out, ui = self.run_hs("install")
        finally:
            os.chmod(nb, 0o755)
        self.assertEqual(rc, 0, out)
        self.assertIn("Installed F36 (3 files)", ui)
        self.assertIn("USB read-only: backup on HU only", ui)
        self.assertFalse(os.path.exists(os.path.join(nb, "backup")))
        self.assertEqual(len(open(os.path.join(self.state, "stock", "stock.txt")).read().splitlines()), 3)
        for p, d in self.heroes("f36").items():
            self.assertEqual(d, new)
        rc, out, ui = self.run_hs("restore")
        self.assertEqual(rc, 0, out)
        self.assertIn("Stock picture restored (3 files)", ui)
        for p, d in self.heroes("f36").items():
            self.assertEqual(d, self.stock[p])

    def test_no_stick(self):
        shutil.rmtree(self.usb)
        os.makedirs(self.usb)
        rc, out, ui = self.run_hs("install")
        self.assertEqual(rc, 1)
        self.assertIn("No picture", ui)

    def test_website_picture_then_stick(self):
        web, stick = png(378, 243, seed=41), png(378, 243, seed=42)
        os.makedirs(os.path.join(self.inbox, "NBTHero"))
        open(os.path.join(self.inbox, "NBTHero", "hero_ALL.png"), "wb").write(web)
        open(os.path.join(self.usb, "NBTHero", "hero_F36.png"), "wb").write(stick)
        rc, out, ui = self.run_hs("status")
        self.assertIn("Website: hero_ALL.png (new)", ui)
        self.assertIn("USB: 1 picture", ui)
        rc, out, ui = self.run_hs("install")                       # a new website picture wins over the stick
        self.assertEqual(rc, 0, out)
        self.assertIn("(6 files)", ui)
        self.assertTrue(all(d == web for p, d in self.heroes("").items()))
        self.assertEqual(os.listdir(os.path.join(self.inbox, "NBTHero")), ["hero_ALL.png"], "nothing written there")
        self.assertEqual(len(os.listdir(os.path.join(self.state, "stock"))), 7)   # 6 stock copies + stock.txt
        rc, out, ui = self.run_hs("install")                       # applied: the stick is the source again
        self.assertEqual(rc, 0, out)
        self.assertTrue(all(d == stick for p, d in self.heroes("f36").items()))
        self.assertTrue(all(d == web for p, d in self.heroes("g30").items()))
        rc, out, ui = self.run_hs("restore")
        self.assertEqual(rc, 0, out)
        self.assertTrue(all(d == self.stock[p] for p, d in self.heroes("").items()))
        shutil.rmtree(self.usb)
        os.makedirs(self.usb)
        rc, out, ui = self.run_hs("install")                       # no stick: the website folder is the source
        self.assertEqual(rc, 0, out)
        self.assertTrue(all(d == web for p, d in self.heroes("").items()))

    def read_state(self, name):
        return open(os.path.join(self.state, name)).read()

    def test_status_lists_for_the_screen(self):
        nb = os.path.join(self.usb, "NBTHero")
        for n in ("hero_G30.png", "hero_ALL.png", "hero_F36.png", "notes.txt", "hero_.png"):
            open(os.path.join(nb, n), "wb").write(png(378, 243, seed=len(n)))
        rc, out, ui = self.run_hs("status")
        self.assertEqual(rc, 0, out)
        self.assertEqual(self.read_state("usb.txt"), "hero_ALL.png\nhero_F36.png\nhero_G30.png\n")
        self.assertEqual(self.read_state("web.txt"), "")
        self.assertIn("USB: 3 pictures", ui)
        self.assertNotIn("Website", ui)
        os.makedirs(os.path.join(self.inbox, "NBTHero"))
        open(os.path.join(self.inbox, "NBTHero", "hero_F36.png"), "wb").write(png(378, 243, seed=5))
        rc, out, ui = self.run_hs("status")
        self.assertEqual(self.read_state("web.txt"), "hero_F36.png\n")
        self.assertIn("Website: hero_F36.png (new)", ui)

    def test_install_picked_file_only(self):
        nb = os.path.join(self.usb, "NBTHero")
        f36, g30, allp = png(378, 243, seed=1), png(378, 243, seed=2), png(378, 243, seed=3)
        open(os.path.join(nb, "hero_F36.png"), "wb").write(f36)
        open(os.path.join(nb, "hero_G30.png"), "wb").write(g30)
        open(os.path.join(nb, "hero_ALL.png"), "wb").write(allp)
        rc, out, ui = self.run_hs("install", "--file", "hero_G30.png")
        self.assertEqual(rc, 0, out)
        self.assertIn("Installed G30 (3 files)", ui)
        self.assertTrue(all(d == g30 for p, d in self.heroes("g30").items()))
        self.assertTrue(all(d == self.stock[p] for p, d in self.heroes("f36").items()))   # not touched
        rc, out, ui = self.run_hs("install", "--file", "hero_X99.png")
        self.assertEqual(rc, 1)
        self.assertIn("hero_X99.png: not on USB", ui)
        rc, out, ui = self.run_hs("install", "--file", "../etc/passwd")
        self.assertEqual(rc, 2)                                       # usage error, nothing run

    def test_install_web_only_when_new(self):
        nb = os.path.join(self.usb, "NBTHero")
        stick, web = png(378, 243, seed=7), png(378, 243, seed=8)
        open(os.path.join(nb, "hero_F36.png"), "wb").write(stick)
        rc, out, ui = self.run_hs("install", "--web")
        self.assertEqual(rc, 1)
        self.assertIn("No picture from the website", ui)
        os.makedirs(os.path.join(self.inbox, "NBTHero"))
        open(os.path.join(self.inbox, "NBTHero", "hero_G30.png"), "wb").write(web)
        rc, out, ui = self.run_hs("install", "--web")
        self.assertEqual(rc, 0, out)
        self.assertIn("Installed G30 (3 files)", ui)
        self.assertTrue(all(d == web for p, d in self.heroes("g30").items()))
        self.assertTrue(all(d == self.stock[p] for p, d in self.heroes("f36").items()))   # stick not used
        self.run_hs("status")
        self.assertEqual(self.read_state("web.txt"), "")              # button hides after install
        rc, out, ui = self.run_hs("install", "--web")
        self.assertEqual(rc, 1)
        self.assertIn("already installed", ui)

    def test_preview_now_and_new_without_writing(self):
        nb = os.path.join(self.usb, "NBTHero")
        g30 = png(378, 243, seed=5)
        open(os.path.join(nb, "hero_G30.png"), "wb").write(g30)
        rc, out, ui = self.run_hs("preview", "--file", "hero_G30.png")
        self.assertEqual(rc, 0, out)
        self.assertIn("Now: G30 bmw (stock)", ui)
        self.assertIn("Will change G30: 3 files", ui)
        before = open(os.path.join(self.state, "before.png"), "rb").read()
        self.assertIn(before, [d for p, d in self.heroes("g30").items() if "/bmw/" in p])
        self.assertEqual(open(os.path.join(self.state, "after.png"), "rb").read(), g30)
        self.assertTrue(all(d == self.stock[p] for p, d in self.heroes("g30").items()))   # nothing written
        self.assertFalse(os.path.exists(os.path.join(nb, "backup", "stock.txt")))
        self.run_hs("install", "--file", "hero_G30.png")
        rc, out, ui = self.run_hs("preview", "--file", "hero_G30.png")
        self.assertIn("Now: G30 bmw (custom)", ui)
        self.assertIn("Already installed", ui)
        self.assertEqual(open(os.path.join(self.state, "before.png"), "rb").read(), g30)
        open(os.path.join(nb, "hero_X99.png"), "wb").write(g30)
        rc, out, ui = self.run_hs("preview", "--file", "hero_X99.png")
        self.assertEqual(rc, 1)
        self.assertIn("No chassis X99", ui)
        open(os.path.join(nb, "hero_F36.png"), "wb").write(png(400, 243))
        rc, out, ui = self.run_hs("preview", "--file", "hero_F36.png")
        self.assertEqual(rc, 1)
        self.assertFalse(os.path.exists(os.path.join(self.state, "after.png")))   # bad picture never shown as new
        self.assertEqual(self.run_hs("preview")[0], 2)                            # needs --file or --web


if __name__ == "__main__":
    unittest.main()
