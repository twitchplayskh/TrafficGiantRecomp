#!/usr/bin/env python3
"""Draws assets/launcher.ico and assets/launcher.png (our own art: a city bus on a road at dusk,
with a skyline behind it). Needs Pillow; the .ico is kept in the tree."""
import os
from PIL import Image, ImageDraw, ImageFilter

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
S = 1024
img = Image.new('RGBA', (S, S), (0, 0, 0, 0))
# rounded tile with an evening sky
grad = Image.new('RGBA', (S, S))
gd = ImageDraw.Draw(grad)
top, bot = (34, 54, 112), (86, 170, 220)
for y in range(S):
    t = y / S
    gd.line([(0, y), (S, y)], fill=(*[int(top[i] + (bot[i] - top[i]) * t) for i in range(3)], 255))
mask = Image.new('L', (S, S), 0)
ImageDraw.Draw(mask).rounded_rectangle([40, 40, S - 40, S - 40], radius=220, fill=255)
art = Image.new('RGBA', (S, S), (0, 0, 0, 0))
art.paste(grad, (0, 0))
d = ImageDraw.Draw(art)
# skyline
sky = (28, 40, 78, 255)
for x0, w, h in ((60, 110, 300), (180, 90, 420), (280, 130, 250), (420, 100, 470), (530, 140, 330),
                 (680, 90, 400), (780, 150, 280), (920, 80, 360)):
    d.rectangle([x0, 640 - h, x0 + w, 640], fill=sky)
    for wy in range(640 - h + 30, 620, 60):   # lit windows
        for wx in range(x0 + 18, x0 + w - 24, 36):
            if (wx * 7 + wy * 3) % 5 < 3:
                d.rectangle([wx, wy, wx + 14, wy + 22], fill=(255, 214, 102, 255))
# road
d.rectangle([0, 640, S, S], fill=(52, 56, 66, 255))
for x in range(20, S, 170):
    d.rectangle([x, 885, x + 100, 905], fill=(240, 240, 240, 255))
# bus
BODY, DARK, GLASS = (255, 168, 38, 255), (40, 30, 24, 255), (170, 222, 245, 255)
d.rounded_rectangle([150, 470, 880, 820], radius=60, fill=BODY)
d.rectangle([150, 730, 880, 760], fill=(222, 120, 20, 255))
for x in range(200, 700, 125):   # side windows
    d.rounded_rectangle([x, 520, x + 100, 640], radius=16, fill=GLASS)
d.rounded_rectangle([720, 520, 850, 690], radius=20, fill=GLASS)   # windscreen / door
d.rectangle([782, 520, 790, 690], fill=BODY)
d.rounded_rectangle([830, 740, 872, 780], radius=10, fill=(255, 245, 200, 255))   # headlight
d.rectangle([300, 470, 520, 500], fill=(222, 120, 20, 255))   # roof sign
for cx in (310, 720):   # wheels
    d.ellipse([cx - 78, 740, cx + 78, 896], fill=DARK)
    d.ellipse([cx - 36, 782, cx + 36, 854], fill=(150, 150, 160, 255))
img.alpha_composite(Image.composite(art, Image.new('RGBA', (S, S)), mask))
img = img.filter(ImageFilter.SMOOTH)
os.makedirs(os.path.join(ROOT, 'assets'), exist_ok=True)
img.save(os.path.join(ROOT, 'assets', 'launcher.ico'), sizes=[(256, 256), (128, 128), (64, 64), (48, 48), (32, 32), (16, 16)])
img.resize((256, 256), Image.LANCZOS).save(os.path.join(ROOT, 'assets', 'launcher.png'))
print('assets/launcher.ico')
