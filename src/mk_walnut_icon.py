#!/usr/bin/env python3
"""Generate the Walnut-CGB hub icon: a little Atomic-Purple Game Boy Color.
Writes a 64x64 transparent PNG (palette-quantised by mkicon at build time)."""
from PIL import Image, ImageDraw

PURPLE = (123, 44, 191)      # atomic purple body
PURPLE_D = (90, 24, 140)
BEZEL = (35, 35, 46)
SCREEN = (155, 188, 15)      # DMG green
SCREEN_D = (107, 138, 20)
DPAD = (32, 32, 44)
AB = (185, 54, 107)          # magenta-red buttons
SYS = (160, 160, 175)

im = Image.new('RGBA', (64, 64), (0, 0, 0, 0))
d = ImageDraw.Draw(im)
# body
d.rounded_rectangle([3, 3, 60, 60], radius=9, fill=PURPLE)
d.rounded_rectangle([3, 44, 60, 60], radius=9, fill=PURPLE_D)
# screen bezel + screen
d.rounded_rectangle([13, 9, 50, 33], radius=4, fill=BEZEL)
d.rectangle([17, 13, 46, 29], fill=SCREEN)
for i, x in enumerate((24, 32, 40)):
    d.ellipse([x - 2, 19, x + 2, 23], fill=SCREEN_D)
# D-pad cross (left)
cx, cy = 16, 48
d.rectangle([cx - 3, cy - 9, cx + 3, cy + 9], fill=DPAD)
d.rectangle([cx - 9, cy - 3, cx + 9, cy + 3], fill=DPAD)
d.ellipse([cx - 3, cy - 3, cx + 3, cy + 3], fill=BEZEL)
# A / B buttons (right, diagonal)
d.ellipse([38, 38, 50, 50], fill=AB)
d.ellipse([47, 47, 59, 59], fill=AB)
# Start / Select pills (bottom centre)
d.ellipse([24, 55, 34, 59], fill=SYS)
d.ellipse([37, 55, 47, 59], fill=SYS)
im.save('buildtmp/walnut-icon.png')
print('wrote buildtmp/walnut-icon.png')
