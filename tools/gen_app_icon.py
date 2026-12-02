#!/usr/bin/env python3
"""Rasterize assets/app-icon.svg to assets/app-icon.png (256×256).

The SVG is the Font Logos FFmpeg mark (Nerd Fonts glyph nf-linux-ffmpeg / linux-ffmpeg,
U+F384 in glyphnames.json, Nerd Fonts 3.5.1). Needs rsvg-convert only when regenerating;
the PNG is committed so normal builds do not.
"""
import os, subprocess
root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
svg = os.path.join(root, "assets/app-icon.svg")
png = os.path.join(root, "assets/app-icon.png")
subprocess.check_call(["rsvg-convert", "-w", "256", "-h", "256", svg, "-o", png])
print("wrote", png)
