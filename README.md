# zemybox

**English** | [한국어](README.ko.md)

A music-only firmware for the YP3 music player (SL6801 chip, 128×160 screen).
It is based on [Rockbox](https://www.rockbox.org/) and its YP3 port
([jaydens-tasty-slop/rockbox](https://github.com/jaydens-tasty-slop/rockbox)).

## What is different

- A 3×3 icon main menu (Music, Now Playing, Playlists, Radio, Recording,
  Tools, Bluetooth, Settings), the CoverFull128 theme, and Korean as the
  built-in language (Galmuri11 font)
- A recording menu (start, recordings, high or normal quality, voice
  activated) with its own recording screen and a save prompt on stop
- The database is updated only from Settings › Database (never at boot or
  after USB)
- A key pressed on a dark screen only lights it
- A volume bar, FM presets without a keyboard, and a small card set
  (no games or demos)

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
