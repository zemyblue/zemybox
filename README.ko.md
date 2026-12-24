# zemybox

[English](README.md) | **한국어**

YP3(SL6801 칩, 128×160 화면) 음악 플레이어를 위한 음악 전용 펌웨어입니다.
[Rockbox](https://www.rockbox.org/)와 그 YP3 포팅
([jaydens-tasty-slop/rockbox](https://github.com/jaydens-tasty-slop/rockbox))을
바탕으로 만들었습니다.

## 무엇이 다른가

- 아이콘 메인 메뉴(음악, 재생, 목록, 파일, 영상, 라디오, 녹음, 연결, 설정,
  도구, 아홉 칸을 넘으면 한 줄씩 밀려 올라감)와 CoverFull128 테마,
  한국어 기본 언어(Galmuri11 글꼴)
- 녹음 메뉴(녹음 시작, 녹음 목록, 고음질/일반 음질, 소리 감지 녹음)와
  전용 녹음 화면, 멈출 때 저장 확인
- 데이터베이스는 설정 › 데이터베이스에서만 갱신(부팅·USB 뒤 자동 갱신 없음)
- 꺼진 화면에서 누른 첫 버튼은 화면만 켬
- 음량 막대, 키보드 없는 FM 프리셋, 작은 카드 구성(게임·데모 제외)
- 동영상 플레이어(메인 메뉴 › 영상)와 사진 뷰어

## 재생할 수 있는 파일

| | 형식 |
|---|---|
| 음악 | MP3, MP2, AAC(M4A), Ogg Vorbis, Opus, WMA, FLAC, ALAC, WAV, AIFF, APE, WavPack, TTA, Shorten, Speex, AC-3, ATRAC3, AU, 게임기 음악 SPC·AY·GBS·MOD |
| 재생 목록 | M3U, M3U8, CUE |
| 영상 | AVI, MKV, MP4, MOV 안의 MJPEG(baseline) 또는 MPEG-1/2(160×128까지) 그림과 MP2, PCM, IMA ADPCM 소리 |
| 자막 | 영상과 이름이 같은 `.srt`, `.vtt`를 옆에 두기, MKV 안의 SRT·ASS·WebVTT |
| 사진 | JPEG, PNG, GIF, BMP, PPM |
| 글 | TXT, MD, NFO(EPUB 책은 먼저 TXT로 바꾸기), LRC 가사 |

휴대폰·유튜브 영상은 대부분 H.264, H.265, VP9 그림에 AAC 소리라서 바꿔야
합니다. ffmpeg로 이렇게 바꿉니다(도구 저장소의 `scripts/video_yp3.sh`와 같음).

```
ffmpeg -i IN.mp4 -vf "scale=160:128:force_original_aspect_ratio=decrease,pad=160:128:(ow-iw)/2:(oh-ih)/2,fps=15,format=yuvj420p" \
    -c:v mjpeg -q:v 5 -c:a mp2 -b:a 160k -ar 44100 -ac 2 OUT.avi
```

1분에 4MB 정도입니다. 영상은 카드의 `/Videos` 폴더에 넣습니다.

## 앨범 아트

커버는 **114×114 이하의 BMP 그림**만 보입니다. JPEG·PNG를 풀 메모리가 없어서
대부분의 MP3 안에 든 JPEG·PNG 커버는 건너뛰고, 더 큰 BMP도 줄이지 않습니다.
아래 둘 중 하나로 넣습니다.

- 곡 옆(또는 한 단계 위 폴더)에 `cover.bmp`, `<앨범 이름>.bmp`,
  `<곡 파일 이름>.bmp`로 두기
- MP3의 ID3 태그에 BMP 그림(APIC, `image/bmp`)으로 넣기

가장 쉬운 방법: 컴퓨터에서 **https://zemyblue.github.io/zemybox/** 를 열고
카드의 음악 폴더를 고르면, 페이지가 곡 옆에 BMP를 만들어 줍니다(폴더의 곡들이
같은 그림이면 `cover.bmp` 하나, 다르면 `<곡 이름>.bmp`). 모두 브라우저 안에서
처리해서 파일이 컴퓨터 밖으로 나가지 않고, 음악 파일은 바꾸지 않습니다.
크롬·엣지는 카드에 바로 쓰고, 다른 브라우저는 ZIP으로 받아 카드에 풉니다.
페이지는 `tools/yp3/cover-web/index.html`이고, 내려받아 열어도 됩니다.

컴퓨터 없이: 기기에서 도구 › 응용 프로그램 › `cover_bmp`를 실행하면 카드의
JPEG 커버로 같은 BMP를 만듭니다(PNG 커버는 웹 페이지를 쓰세요). 곡이 수백 곡이면
처음 한 번은 몇 분 걸리고, 다음부터는 새로 넣은 곡만 바꿉니다.

Python이 있으면 `tools/yp3/cover_bmp.py`로 폴더째 바꿀 수도 있습니다(Python 3,
`pip install mutagen`, ffmpeg 필요). MP3마다 이미 들어 있는 커버로 BMP 그림을
태그에 더하고(원래 커버는 휴대폰·PC용으로 그대로 둠), 그 밖의 음악 폴더에는
`cover.bmp`를 만듭니다. 먼저 `--dry-run`으로 무엇이 바뀌는지 볼 수 있습니다.

```
python3 tools/yp3/cover_bmp.py /Volumes/CARD/Music
```

그림 하나를 직접 만들려면 ffmpeg로(정사각형으로 자르고 24비트 BMP로):

```
ffmpeg -i cover.jpg -vf "crop='min(iw,ih)':'min(iw,ih)',scale=114:114" -pix_fmt bgr24 cover.bmp
```

## 빌드와 설치

- 패키지: `tools/yp3/release.sh`
- 플래시와 카드 동기화: [rockslop](https://rockslop.jayd.ml)
  (`rockslop-cli flash <패키지>.tar.xz`)
- 카드의 `.rockbox` 폴더와 `rockbox.*` 파일 이름은 rockslop과 맞추기 위해
  그대로 씁니다.

## 라이선스

GNU General Public License 버전 2 또는 그 이후 버전입니다(`LICENSE`, `docs/COPYING`과 같은 내용).
Rockbox 기여자들의 저작권 표시는 각 소스 파일에 그대로 남아 있습니다.
글꼴, 아이콘, 플러그인 등 함께 들어 있는 것들은 각자의 라이선스를 따릅니다
(카드의 `.rockbox/licenses`).
