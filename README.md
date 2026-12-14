# RETROLINK

구형 컴퓨터와 최신 브라우저가 같은 대화방과 게시판을 이용하는 PC통신 체험 프로젝트입니다. C 서버 한 개가 Telnet, 구형 브라우저용 HTTP 폼, 최신 브라우저의 WebSocket 접속을 처리하고 실제 송수신 이벤트를 웹 화면에 표시합니다.

2026 네트워크 프로그래밍 텀프로젝트 · 부산가톨릭대학교 컴퓨터정보공학과 · 20220600 이윤승

## 구현 내용

- `select()` 기반 다중 접속과 연결별 수신 버퍼
- 비차단 소켓, 부분 송신 처리와 송신 대기 버퍼
- 닉네임, 번호 메뉴, 공용 대화방과 접속자 목록
- 게시글 작성, 목록, 조회와 `board.tsv` 파일 저장 및 재시작 복원
- IE5 호환 HTML 폼, 쿠키 세션, 주기적 화면 갱신
- 최신 웹의 WebSocket 실시간 송수신과 통신 관찰 화면
- UTF-8 내부 처리와 CP949 / EUC-KR 경계 변환

처음 계획한 Python 중계 기능은 C 서버 안에 통합했습니다. 서비스 실행에는 Python 서버가 필요하지 않습니다. Python은 선택 사항인 자동 시험에서만 사용합니다.

## 실행

Ubuntu/Linux의 GCC와 POSIX 소켓 환경을 기준으로 합니다. `server.c`와 `web` 폴더가 있는 저장소 루트에서 실행합니다. 다른 운영체제로 옮길 때는 그 기기에서 다시 컴파일하세요.

```bash
gcc server.c -o server
./server
```

기본 설정은 모든 IPv4 주소에서 대기하며 Telnet은 `2323`, 웹은 `8080` 포트를 사용합니다. 설정을 바꿀 때는 다음 옵션을 사용합니다.

```bash
./server --host 0.0.0.0 --telnet-port 2323 --http-port 8080
./server --help
```

| 접속 방법 | 주소 또는 명령 |
| --- | --- |
| 서버와 같은 컴퓨터의 최신 웹 | `http://127.0.0.1:8080/` |
| 서버와 같은 컴퓨터의 구형 웹 | `http://127.0.0.1:8080/legacy` |
| 다른 기기의 최신 웹 | `http://서버의_LAN_IP:8080/` |
| 다른 기기의 IE5 / IE6 | `http://서버의_LAN_IP:8080/legacy` |
| Telnet | `telnet 서버의_LAN_IP 2323` |

`127.0.0.1`은 접속하는 기기 자신을 가리킵니다. 다른 노트북에서는 서버 컴퓨터의 LAN IP를 입력해야 합니다. `0.0.0.0`은 서버가 대기할 주소이며 클라이언트가 입력할 접속 주소가 아닙니다.

같은 공유기의 LAN에서 접속하고 서버 컴퓨터의 방화벽 허용 상태를 확인하세요. WSL 서버는 Windows에서 WSL로 포트 전달이 필요한 구성도 있습니다. 맥북에서 직접 실행한다면 WSL용 포트 전달은 사용하지 않습니다.

## Telnet 사용

접속 후 닉네임을 입력하면 번호 메뉴가 나옵니다.

| 입력 | 기능 |
| --- | --- |
| `1` | 공용 대화방 |
| `2` | 접속자 목록 |
| `3` | 게시판 |
| `0` | 메뉴에서 종료 |
| `/menu` | 메뉴로 돌아가기 |
| `/who` | 접속자 목록 |
| `/post 제목\|본문` | 게시글 작성 |
| `/list` | 게시글 목록 |
| `/read 번호` | 게시글 조회 |
| `/encoding cp949` | 단말 인코딩 선택. `euc-kr`, `utf-8`도 지원 |
| `/quit` | 접속 종료 |

예를 들어 대화방에 입장한 뒤 영문 메시지를 입력하고 다른 브라우저에서 수신되는지 확인할 수 있습니다. 게시글의 제목과 본문은 `|` 문자로 나눕니다.

Windows XP 기본 Telnet의 테스트와 순수 DOS 테스트는 구분합니다. 실제 DOS에서는 DOS용 네트워크 드라이버와 Telnet 클라이언트가 필요합니다. mTCP를 사용할 경우 비표준 Telnet 포트의 모드를 명시할 수 있습니다.

```text
TELNET -sessiontype telnet 서버의_LAN_IP 2323
```

DOS의 한글 표시와 입력은 클라이언트와 한글 환경도 함께 확인해야 합니다.

## 검증 현황

2026년 12월 12일의 최종 소스에서 일반 빌드 41개 시험과 ASan/UBSan 빌드의 동일한 41개 시험을 각각 통과했습니다. 기록은 [verification](verification)에 보관했습니다. 20명 동시 이용, 분할 및 병합 입력, 느린 수신자, 세 접속 경로의 공통 서비스와 파일 복원을 포함합니다.

2026년 12월 14일 전달받은 실제 장비 결과는 다음과 같습니다.

| 환경 | 확인한 범위 |
| --- | --- |
| Windows 98 유선 LAN | 유선 연결 가능 확인 |
| Windows 98 Wi-Fi | Windows 98용 Wi-Fi 드라이버 확보가 어려워 무선 테스트 미실시 |
| Windows XP / IE6 | 웹 접속 테스트 실시 |
| Windows XP 기본 Telnet | 접속 방법 안내 단계. 성공 결과는 아직 확인하지 않음 |
| Windows 98 / IE5 / 순수 DOS Telnet | 추가 검증 예정 |

자동 시험이 실제 IE5의 화면 표시나 DOS 입력기, Wi-Fi 장비 조합의 검증을 대신하지는 않습니다. Windows 98용 Wi-Fi 칩셋과 지원 드라이버를 확보한 뒤 IE5와 DOS Telnet을 각각 검증할 계획입니다.

관찰 화면의 바이트 수는 실제 `recv()`와 `send()` 반환값입니다. TCP 패킷 수, 재전송 횟수나 상대 단말의 표시 완료를 측정한 값은 아닙니다. 전화 걸기 화면과 모뎀 소리는 체험용 연출입니다.

## 자동 시험 실행

선택 사항입니다. Python 3.11 이상과 시험용 `aiohttp`가 필요하며, 서버 실행에는 이 의존성이 필요하지 않습니다.

```bash
python3 -m venv .venv
. .venv/bin/activate
python -m pip install -r tests/requirements.txt
python tests/run_tests.py --build
```

Linux에서 메모리 오류 검사 빌드를 시험할 때:

```bash
python tests/run_tests.py --build --sanitizers
```

시험은 임시 데이터와 로컬 포트를 사용하며 결과는 기본적으로 `build/test-results.json`에 저장합니다. 이미 컴파일한 파일을 시험할 때는 `--binary ./server`를 사용할 수 있습니다.

## 파일과 자료

| 경로 | 내용 |
| --- | --- |
| [server.c](server.c) | C 서버 전체 소스 |
| [web](web) | 최신 웹 HTML, CSS, JavaScript |
| [tests](tests) | 기존 네트워크 시험 코드와 실행 도구 |
| [verification](verification) | 자동 시험 기록과 실제 장비 확인 범위 |
| [수행계획서](docs/proposal.pdf) | 원본 수행계획서 |
| [14주차 진행보고서 PDF](docs/week14-progress.pdf) / [HWP](docs/week14-progress.hwp) | 당시 진행보고서 원본 |
| [개발 결과보고서](docs/development-report.pdf) | 원본 계획서 8쪽과 개발 결과 3쪽, 총 11쪽 |
| [최종 발표 PPT](docs/presentation.pptx) | 편집 가능한 10장 발표 자료. 발표자 노트와 대본 제외 |

진행보고서는 당시 작성한 자료이며, 최종 구조와 최신 테스트 범위는 이 README 및 개발 결과보고서를 기준으로 확인하세요. 발표 자료의 사진 자리에는 `여기사진`이 표시되어 있습니다.

플랫폼에 따라 달라지는 실행 파일과 실행 중 생성하는 게시판 데이터, 중간 산출물은 저장소에서 제외합니다. 내려받은 뒤 직접 컴파일하면 됩니다.

## AI 활용과 향후 작업

Codex를 코드 작성 보조, 오류 분석, 시험 사례 도출과 코드 정리에 활용했습니다. 서비스 실행 중 AI API는 호출하지 않습니다.

향후 작업은 Windows 98의 무선 및 실제 IE5/DOS 검증, 파일 전송, 여러 대화방, 시리얼 중계와 실제 모뎀 접속입니다.

발표 자료에 사용한 NeoDunggeunmo 글꼴은 SIL Open Font License 1.1을 따릅니다. [글꼴 라이선스](docs/fonts/NeoDunggeunmo-OFL.txt)와 [원본 프로젝트](https://github.com/neodgm/neodgm)를 참고하세요.
