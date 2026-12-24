#!/usr/bin/env python3
"""Album art the YP3 can show: BMP pictures of at most 114x114.

zemybox has no JPEG/PNG decoder (no memory for it), so the JPEG or PNG
cover inside most music files is skipped (firmware/export/config/yp3.h).
This tool makes the BMP covers the player reads:

- MP3: a 114x114 BMP picture is added to the ID3 tag, made from the JPEG
  or PNG picture already there. The original picture stays first, so phones
  and PCs still show it; the player skips it and reads the BMP
  (lib/rbcodec/metadata/id3tags.c). The tag is saved as ID3v2.3; the
  sound is not touched. An MP3 that already has a BMP picture is left alone.
- Any other folder of music whose files got no BMP in their tags: a
  cover.bmp beside them, made from cover/folder/front.jpg|png in that
  folder or else from the first picture inside a music file there.

usage: cover_bmp.py [--dry-run] [--no-embed] [--size N] PATH...
PATH: music files or folders (searched below). Run it on a copy, or on the
card, after copying the music over.

needs: Python 3, mutagen (pip install mutagen), ffmpeg
"""
import argparse
import subprocess
import sys
from pathlib import Path

try:
    import mutagen
    from mutagen.id3 import APIC, ID3, ID3NoHeaderError
except ImportError:
    sys.exit("mutagen is needed: pip install mutagen")

MUSIC = {".mp3", ".flac", ".m4a", ".mp4", ".ogg", ".opus", ".wma", ".ape",
         ".wv", ".wav", ".aiff", ".aif", ".mp2"}
FOLDER_IMAGES = ("cover", "folder", "front")
TAG_DESC = "yp3"   # description of the BMP picture this tool adds


def to_bmp(data, size):
    """Any picture -> centre-cropped square size x size 24-bit BMP."""
    vf = f"crop='min(iw,ih)':'min(iw,ih)',scale={size}:{size}:flags=lanczos"
    return subprocess.run(
        ["ffmpeg", "-v", "error", "-f", "image2pipe", "-i", "-", "-vf", vf,
         "-pix_fmt", "bgr24", "-f", "image2pipe", "-vcodec", "bmp", "-"],
        input=data, capture_output=True, check=True).stdout


def embedded_picture(path):
    """The first JPEG/PNG picture inside a music file, or None."""
    try:
        f = mutagen.File(path)
    except Exception:
        return None
    if f is None:
        return None
    for p in getattr(f, "pictures", []):          # FLAC, Ogg
        if p.data:
            return p.data
    tags = f.tags
    if tags is None:
        return None
    if hasattr(tags, "getall"):                   # ID3
        for p in tags.getall("APIC"):
            if p.mime.lower() != "image/bmp" and p.data:
                return p.data
    covr = tags.get("covr") if hasattr(tags, "get") else None   # MP4
    if covr:
        return bytes(covr[0])
    return None


def embed_mp3(path, size, dry_run):
    """Add the BMP picture to an MP3. 'added', 'had' or None (no picture)."""
    try:
        tags = ID3(path)
    except ID3NoHeaderError:
        return None
    pics = tags.getall("APIC")
    if any(p.mime.lower() == "image/bmp" for p in pics):
        return "had"
    src = next((p for p in pics if p.data), None)
    if src is None:
        return None
    if dry_run:
        return "added"
    bmp = to_bmp(src.data, size)
    others = [p for p in pics if p is not src]
    tags.delall("APIC")
    tags.add(src)                 # the original first, then the BMP
    for p in others:
        tags.add(p)
    tags.add(APIC(encoding=0, mime="image/bmp", type=3, desc=TAG_DESC, data=bmp))
    tags.save(path, v2_version=3)
    return "added"


def folder_picture(folder, tracks):
    for name in FOLDER_IMAGES:
        for ext in (".jpg", ".jpeg", ".png"):
            for p in folder.iterdir():
                if p.name.lower() == name + ext and p.is_file():
                    return p.read_bytes(), p.name
    for t in tracks:
        data = embedded_picture(t)
        if data:
            return data, t.name
    return None, None


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("paths", nargs="+", type=Path)
    ap.add_argument("--dry-run", action="store_true", help="only say what would change")
    ap.add_argument("--no-embed", action="store_true",
                    help="leave MP3 tags alone, write cover.bmp files only")
    ap.add_argument("--size", type=int, default=114, help="side in pixels (at most 114)")
    a = ap.parse_args()
    if not 1 <= a.size <= 114:
        sys.exit("--size: the player reads at most 114x114")

    folders = {}
    for root in a.paths:
        files = [root] if root.is_file() else sorted(root.rglob("*"))
        for p in files:
            if p.is_file() and p.suffix.lower() in MUSIC and not p.name.startswith("._"):
                folders.setdefault(p.parent, []).append(p)
    if not folders:
        sys.exit("no music files found")

    embedded = covers = missing = 0
    for folder, tracks in sorted(folders.items()):
        without = []
        for t in tracks:
            r = None
            if t.suffix.lower() == ".mp3" and not a.no_embed:
                r = embed_mp3(t, a.size, a.dry_run)
            if r == "added":
                embedded += 1
            if r is None:
                without.append(t)
        if not without:
            continue
        if any(p.name.lower() == "cover.bmp" for p in folder.iterdir()):
            continue
        data, src = folder_picture(folder, without)
        if data is None:
            missing += len(without)
            print(f"no picture: {folder}")
            continue
        print(f"cover.bmp from {src}: {folder}")
        if not a.dry_run:
            (folder / "cover.bmp").write_bytes(to_bmp(data, a.size))
        covers += 1

    what = "would add" if a.dry_run else "added"
    print(f"{what}: BMP in {embedded} MP3 tags, {covers} cover.bmp; "
          f"{missing} tracks without any picture")


if __name__ == "__main__":
    main()
