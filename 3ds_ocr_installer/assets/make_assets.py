#!/usr/bin/env python3
"""Generate 3DS CIA icon.png (48x48), banner.png (256x128), and silent audio.wav."""

import os
import struct
import wave
from PIL import Image, ImageDraw, ImageFont

OUT_DIR = os.path.dirname(os.path.abspath(__file__))


def make_icon(path: str) -> None:
    img = Image.new("RGBA", (48, 48), (18, 28, 48, 255))
    d = ImageDraw.Draw(img)
    d.rounded_rectangle([2, 2, 45, 45], radius=8, fill=(24, 42, 74, 255), outline=(0, 210, 255, 255), width=2)
    d.rectangle([8, 11, 39, 14], fill=(0, 229, 255, 255))
    d.text((9, 17), "OCR", fill=(255, 255, 255, 255))
    d.rectangle([8, 34, 39, 38], fill=(80, 220, 140, 255))
    img.save(path, "PNG")


def make_banner(path: str) -> None:
    img = Image.new("RGBA", (256, 128), (16, 24, 42, 255))
    d = ImageDraw.Draw(img)
    d.rounded_rectangle([6, 6, 249, 121], radius=12, fill=(22, 36, 64, 255), outline=(0, 210, 255, 255), width=2)
    d.text((28, 26), "3DS Japanese OCR", fill=(0, 229, 255, 255))
    d.text((28, 54), "One-Touch Installer", fill=(255, 255, 255, 255))
    d.text((28, 84), "Offline + Online Plugin", fill=(120, 235, 170, 255))
    img.save(path, "PNG")


def make_silent_wav(path: str) -> None:
    sample_rate = 22050
    num_samples = sample_rate // 4  # 0.25s silence
    with wave.open(path, "wb") as wf:
        wf.setnchannels(1)
        wf.setsampwidth(2)
        wf.setframerate(sample_rate)
        wf.writeframes(struct.pack("<" + "h" * num_samples, *([0] * num_samples)))


if __name__ == "__main__":
    make_icon(os.path.join(OUT_DIR, "icon.png"))
    make_banner(os.path.join(OUT_DIR, "banner.png"))
    make_silent_wav(os.path.join(OUT_DIR, "audio.wav"))
    print("Generated installer assets in", OUT_DIR)
