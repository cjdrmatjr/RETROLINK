# 검증 자료

- `tests-normal-20261212.json`: 2026년 12월 12일 일반 빌드의 기존 41개 시험 결과
- `tests-asan-20261212.json`: 같은 날 ASan/UBSan 빌드로 실행한 동일한 41개 시험 결과
- `hardware-tests.json`: 2026년 12월 14일 수행자가 알려준 실제 장비 테스트 결과와 남은 검증
- `tests-upload-20261214.json`: 업로드할 저장소 구조에서 다시 컴파일해 기존 41개 시험을 모두 통과한 기록

두 기존 자동 시험 기록의 `server.c` SHA-256은 다음과 같습니다.

```text
bc3bad4ed1a3ebd9eee47a2a6b7150c2b4864657671942336acff1d3c5f3b34d
```

실제 DOS 클라이언트나 IE5를 실행한 시험과 프로토콜 자동 시험은 구분합니다. Windows XP의 기본 Telnet은 Windows용 클라이언트이며 순수 DOS 검증을 대신하지 않습니다.

추가 실행 기록은 각 JSON의 실행 시각과 빌드 종류, 소스 해시를 확인하세요.
