# zemybox

**English** | [한국어](README.ko.md)

A music-only firmware for the YP3 music player (SL6801 chip, 128×160 screen).
It is based on [Rockbox](https://www.rockbox.org/) and its YP3 port
([jaydens-tasty-slop/rockbox](https://github.com/jaydens-tasty-slop/rockbox)).

## What is different

- An icon main menu (Music, Now Playing, Playlists, Files, Video, Radio,
  Recording, Connect, Settings, Tools) that scrolls a row at a time past
  nine tiles, the CoverFull128 theme, and Korean as the built-in language
  (Galmuri11 font)
- A recording menu (start, recordings, high or normal quality, voice
  activated) with its own recording screen and a save prompt on stop
- The database is updated only from Settings › Database (never at boot or
  after USB)
- A key pressed on a dark screen only lights it
- A volume bar, FM presets without a keyboard, and a small card set
  (no games or demos)
- A video player (main menu › Video) and an image viewer

## Supported files

| | Formats |
|---|---|
| Music | MP3, MP2, AAC (M4A), Ogg Vorbis, Opus, WMA, FLAC, ALAC, WAV, AIFF, APE, WavPack, TTA, Shorten, Speex, AC-3, ATRAC3, AU; chip music SPC, AY, GBS, MOD |
| Playlists | M3U, M3U8, CUE |
| Video | AVI, MKV, MP4, MOV with MJPEG (baseline) or MPEG-1/2 (up to 160×128) pictures and MP2, PCM or IMA ADPCM sound |
| Captions | `.srt` or `.vtt` named after the video, beside it; SRT, ASS or WebVTT tracks inside an MKV |
| Pictures | JPEG, PNG, GIF, BMP, PPM |
| Text | TXT, MD, NFO (an EPUB book: convert it to TXT first); LRC lyrics |

Most videos (phones, YouTube: H.264, H.265 or VP9 with AAC sound) need
converting. With ffmpeg, as the tools repository's `scripts/video_yp3.sh`
does:

```
ffmpeg -i IN.mp4 -vf "scale=160:128:force_original_aspect_ratio=decrease,pad=160:128:(ow-iw)/2:(oh-ih)/2,fps=15,format=yuvj420p" \
    -c:v mjpeg -q:v 5 -c:a mp2 -b:a 160k -ar 44100 -ac 2 OUT.avi
```

That is about 4 MB a minute. Put videos in the card's `/Videos` folder.

## Build and install

- Package: `tools/yp3/release.sh`
- Flash and card sync: [rockslop](https://rockslop.jayd.ml)
  (`rockslop-cli flash <package>.tar.xz`)
- The card's `.rockbox` folder and the `rockbox.*` file names are kept as
  they are, so that rockslop works with them.

## Licence

GNU General Public License, version 2 or (at your option) any later version
(`LICENSE`, the same text as `docs/COPYING`). The copyright notices of the
Rockbox contributors stay in each source file. Fonts, icons, plugins and the
other parts shipped with it keep their own licences (`.rockbox/licenses` on
the card).
