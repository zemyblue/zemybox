# zemybox

YP3(SL6801 칩, 128×160 화면) 음악 플레이어를 위한 음악 전용 펌웨어입니다.
[Rockbox](https://www.rockbox.org/)와 그 YP3 포팅
([jaydens-tasty-slop/rockbox](https://github.com/jaydens-tasty-slop/rockbox))을
바탕으로 만들었습니다.

A music-only firmware for the YP3 player, based on Rockbox and its YP3 port.

## 무엇이 다른가

- 3×3 아이콘 메인 메뉴(음악, 재생, 목록, 라디오, 녹음, 도구, 연결, 설정)와
  CoverFull128 테마, 한국어 기본 언어(Galmuri11 글꼴)
- 녹음 메뉴(녹음 시작, 녹음 목록, 고음질/일반 음질, 소리 감지 녹음)와
  전용 녹음 화면, 멈출 때 저장 확인
- 데이터베이스는 설정 › 데이터베이스에서만 갱신(부팅·USB 뒤 자동 갱신 없음)
- 꺼진 화면에서 누른 첫 버튼은 화면만 켬
- 음량 막대, 키보드 없는 FM 프리셋, 작은 카드 구성(게임·데모 제외)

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
