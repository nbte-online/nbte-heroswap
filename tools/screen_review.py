#!/usr/bin/env python3
"""screen_review - the HeroSwap screens in the emulator on one picture: status, pictures on the USB stick, preview.

Emulator only. The screens are reached through the menus (the app has no idle poll to open them itself), so the
paths below are by position: English HMI, the plugin set of this repository, and the emulator's USB stick with
NBTHero pictures. Nothing is installed: the review stops at the "Now / New" preview.

  screen_review.py                 the sheet in work/heroswap-screen.png
  screen_review.py --out FILE.png
  screen_review.py --check GOLDEN.png   compare with an earlier sheet; exit status 1 and the new one in work/
"""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "vendor"))

from nbte.emu import screens                                                # noqa: E402

HERO_IMAGE = ("m", 4, 5, 4)                # main menu > My Vehicle > Apps > Hero Image
PAGES = [
    ("status", HERO_IMAGE, (screens.TOP,)),
    ("pictures on the USB stick", None, ("key:ret",)),      # "Install from USB": the first row the cursor stops on
    ("preview of the first picture", None, ("key:ret",)),
]

if __name__ == "__main__":
    screens.menu_review_main(sys.argv[1:], PAGES, "heroswap-screen", os.path.join(ROOT, "work"))
