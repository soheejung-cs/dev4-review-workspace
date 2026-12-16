# 보안 코딩 규칙 — SEI CERT C·C++ 판정 표 (정확성·메모리 안전 층)

사용자 승인 2026-12-16("이건 전부 승인한다" — 반성-및-제안 §7-2, claude-workspace `projects/harness-evolution-20261216/`).
성능규칙집 사용 규약 3 의 "정확성 > **메모리 안전성** > 가독성 > 성능" 중 메모리 안전·정의되지 않은 동작 층의 정본이다.
SQL 의미·경계·동작표는 CERT 가 다루지 않는다 — 그 층은 자가진화 등록부(원칙 P-NN)와 [`harness/근본원인-우선.md`](../harness/근본원인-우선.md).

## 0. 쓰는 법
- **ID 인용**: `.c` 의 지적은 `-C` ID, `.cpp` 는 `-CPP` ID(코드 스타일이 기준 — CUBRID 의 `.c` 가 C++17 로 컴파일돼도 C 규칙으로 본다). ID 꼴은 `tools/harness/rule_ids.py`(축은 모두 `CERT`).
- **콜드패스에도 적용한다** — 오류·초기화·종료 경로의 누수·이중 해제가 CERT 의 주 대상이다. 성능규칙집 사용 규약 2(콜드패스 제외)의 예외는 이 표 하나다.
- **C 코드에 C++ 관용구를 제안하지 않는다**(성능규칙집 사용 규약 6) — CERT 합격 예가 C++ 관용구면 같은 규칙의 C 쪽 합격 예를 인용한다.
- **중요도(🔴🟡🟢)를 CERT 등급으로 바꾸지 않는다.** CERT 심각도는 보안 기준이라 서버 비정상 종료가 낮음이지만 우리에겐 🔴 다. finding 의 선택 필드 `cert_risk` 에 적고, 크게 어긋나면(L1 인데 🟢, L3 인데 🔴) 판정기가 `needs_judgment` 로 올린다.
- **정적 분석 경고가 많을 때는 L1 부터** 감사한다(SEI "L1 부터 고친다" 를 경고 처리 순서로).
- **리뷰 preamble 에는 diff 가 메모리·정수·오류 경로를 건드릴 때만 들어간다**(사용자 결정 2026-12-16 Q3 "건드릴 때만 해") — 판정은 `tools/harness/cert_scope.py`, 주입 내용은 성능규칙집 18장 「0. 정확성·메모리 안전」 소절 + 아래 표에서 건드린 축의 행.
- 처방은 원인 자리에서 — NULL 검사·0 초기화를 증상 자리에 기계적으로 더하는 것은 CERT 준수가 아니라 덧붙이기다([`harness/근본원인-우선.md`](../harness/근본원인-우선.md) 원칙 2·4).

## 1. 판정 표

위험 = SEI 위험 평가(심각도·가능성·탐지/수선 → 우선순위 P·등급 L), 2026-12-16 back-matter 위험 평가 표(C `gg-risk-assessments`, C++ `ee-risk-assessments`)에서 확인.
원문 칸의 `†` = 규칙 페이지 본문을 열지 않음(번호·위험 값은 위험 평가 표에서 확인), `‡` = 위험 값도 원문에서 확인하지 못함(요약 추출) — 다음 E-05 재확인 때 지운다.
축: **메** 메모리 · **정** 정수·부동소수 · **오** 오류 경로 · **동** 동시성(preamble 조건부 주입은 메·정·오만).

| ID | 판정 문장 | 축 | 이 저장소 사례(등록부) | 위험 | 원문 |
|---|---|---|---|---|---|
| EXP33-C | 모든 경로에서 초기화되기 전에 읽는 지역·구조체 필드가 없나 — 오류 출구가 초기화 전 값을 정리 함수에 넘기는 꼴 포함 | 메 | gdb 에러분기 주입 재현(메모리 howto) | P12 L1 | [exp33-c](https://cmu-sei.github.io/secure-coding-standards/sei-cert-c-coding-standard/rules/expressions-exp/exp33-c) |
| EXP34-C | 실패가 NULL 로 남기는 값을 역참조하지 않나 — 실패 **종류 전부**(이름·함수·부질의·집합 원소)를 본다 | 메 | #107 | P18 L1 | [exp34-c](https://cmu-sei.github.io/secure-coding-standards/sei-cert-c-coding-standard/rules/expressions-exp/exp34-c) |
| MEM30-C | 해제·재할당 뒤 남은 포인터로 접근하거나, 두 정리 경로가 같은 객체를 놓지 않나 | 메 | #044·#087·#090 | P9 L2 | [mem30-c](https://cmu-sei.github.io/secure-coding-standards/sei-cert-c-coding-standard/rules/memory-management-mem/mem30-c) |
| MEM31-C | 오류 출구를 포함한 모든 출구에서 잡은 자원(메모리·DB_VALUE·리스트 파일)을 놓나 | 메 | #062·#184 | P4 L3 | [mem31-c](https://cmu-sei.github.io/secure-coding-standards/sei-cert-c-coding-standard/rules/memory-management-mem/mem31-c) |
| MEM34-C | 동적 할당이 아닌 것(스택·arena·다른 힙의 것)을 해제하지 않나 — 프라이빗 힙 교차 해제 포함 | 메 | 성능규칙집 ALLOC-08·A64 | P9 L2 | [mem34-c](https://cmu-sei.github.io/secure-coding-standards/sei-cert-c-coding-standard/rules/memory-management-mem/mem34-c) |
| MEM35-C | 할당 크기가 담을 객체보다 작지 않나 — 원소 수 × 크기 넘침, 정렬 패딩 | 메 | OR_ALIGNED_BUF(or_buf 도구) | P6 L2 | [mem35-c](https://cmu-sei.github.io/secure-coding-standards/sei-cert-c-coding-standard/rules/memory-management-mem/mem35-c) |
| INT30-C | 부호 없는 연산이 감겨 크기·인덱스가 되지 않나 | 정 | — | P9 L2 | [int30-c](https://cmu-sei.github.io/secure-coding-standards/sei-cert-c-coding-standard/rules/integers-int/int30-c) |
| INT31-C | 좁히는 변환이 값을 잃지 않나 — **검사한 값과 좁히는 값이 같은가** | 정 | #001 | P12 L1 | [int31-c](https://cmu-sei.github.io/secure-coding-standards/sei-cert-c-coding-standard/rules/integers-int/int31-c) |
| INT32-C | 부호 있는 정수 연산(더하기·곱하기·부호 반전·시프트)이 넘치지 않나 | 정 | #006 | P18 L1 | [int32-c](https://cmu-sei.github.io/secure-coding-standards/sei-cert-c-coding-standard/rules/integers-int/int32-c) |
| INT33-C | 나눗셈·나머지의 제수가 0 이 될 수 없나(INT_MIN / -1 포함) | 정 | CBRD-28024 WIDTH_BUCKET | P6 L2 | [int33-c](https://cmu-sei.github.io/secure-coding-standards/sei-cert-c-coding-standard/rules/integers-int/int33-c) |
| FLP34-C | 부동소수 → 정수 변환이 대상 형 범위 안인가 — NaN·±inf 포함 | 정 | #001·#004 | P3 L3 | †[flp34-c](https://cmu-sei.github.io/secure-coding-standards/sei-cert-c-coding-standard/rules/floating-point-flp/flp34-c) |
| ARR30-C | 배열 첨자·포인터가 범위 밖을 만들지 않나 — 경계 원소 ±1 | 메 | #104 | P9 L2 | [arr30-c](https://cmu-sei.github.io/secure-coding-standards/sei-cert-c-coding-standard/rules/arrays-arr/arr30-c) |
| ARR38-C | `memcpy`·`memset`·`strncpy` 같은 라이브러리 호출의 크기 인자가 대상 버퍼 안인가 | 메 | — | P9 L2 | [arr38-c](https://cmu-sei.github.io/secure-coding-standards/sei-cert-c-coding-standard/rules/arrays-arr/arr38-c) |
| STR31-C | 문자열 버퍼가 문자 + 끝 NUL 을 담을 만큼인가(`sprintf`·`strcpy`·다중 바이트 코드셋 길이) | 메 | — | P9 L2 | [str31-c](https://cmu-sei.github.io/secure-coding-standards/sei-cert-c-coding-standard/rules/characters-and-strings-str/str31-c) |
| ERR33-C | 표준·내부 API 의 실패 반환을 검사해 전파하나(반환값을 버리고 성공을 돌려주지 않나) | 오 | #005(static_lint 자동) | P27 L1 | †[err33-c](https://cmu-sei.github.io/secure-coding-standards/sei-cert-c-coding-standard/rules/error-handling-err/err33-c) |
| ERR00-C | (권고) 오류 처리 정책이 일관되나 — `er_set`/`er_clear`/`er_errid_if_has_error` 규약, fallback 이 남긴 오류 | 오 | #106·#120·#123 | P4 L3 | †[err00-c](https://cmu-sei.github.io/secure-coding-standards/sei-cert-c-coding-standard/recommendations/error-handling-err/err00-c) |
| CON43-C | 스레드 사이 공유 상태에 동기화가 있나(성능 COH-01 과 짝) | 동 | #090 | P4 L3 | †[con43-c](https://cmu-sei.github.io/secure-coding-standards/sei-cert-c-coding-standard/rules/concurrency-con/con43-c) |
| CON31-C | 잠긴 뮤텍스를 파괴하지 않나 — 종료·오류 출구 | 동 | — | P4 L3 | †[con31-c](https://cmu-sei.github.io/secure-coding-standards/sei-cert-c-coding-standard/rules/concurrency-con/con31-c) |
| MSC12-C | (권고) 효과가 없거나 실행되지 않는 코드를 남기지 않나 — 덧붙인 분기가 죽은 갈래를 만들지 않나 | 오 | — | P2 L3‡ | †‡(권고 목록 `recommendations/miscellaneous-msc/`) |
| EXP54-CPP | (`.cpp`) 수명이 끝난 객체에 접근하지 않나 — 임시 객체 참조, 소멸 뒤 멤버 | 메 | — (C 쪽 같은 꼴 #044 는 MEM30-C) | P6 L2 | †[exp54-cpp](https://cmu-sei.github.io/secure-coding-standards/sei-cert-cpp-coding-standard/rules/expressions-exp/exp54-cpp) |
| MEM50-CPP | (`.cpp`) 해제된 메모리에 접근하지 않나 — 컨테이너 재할당 뒤 반복자·포인터 | 메 | — (C 쪽 같은 꼴 #044 는 MEM30-C) | P9 L2 | †[mem50-cpp](https://cmu-sei.github.io/secure-coding-standards/sei-cert-cpp-coding-standard/rules/memory-management-mem/mem50-cpp) |

## 2. 정적 분석 경고 감사 — SEI 감사 어휘를 우리 판정에 잇기
분석기(GCC 경고 강화·clang-tidy·cppcheck) 경고를 finding 으로 올릴 때(SEI, Static Analysis Alert Audits: Lexicon & Rules):

| SEI 판정 | finding |
|---|---|
| True | `status=valid` |
| False | `status=invalid` — 억제 목록에 **함수 + 검사 이름 + 이유**(줄 번호가 아니라 — 줄이 움직여도 살게) |
| Complex · Unknown(기본값) | `inconclusive` |
| Dependent | 다른 경고의 판정을 따른다(`merged_from`) |
| 보조: Dead | 지적하지 않음 |
| 보조: Dangerous construct | `[설계 판정]` 후보 |

## 3. 출처
- SEI CERT C 구조(규칙·권고·ID·위험 평가): https://cmu-sei.github.io/secure-coding-standards/sei-cert-c-coding-standard/front-matter/introduction/how-this-coding-standard-is-organized
- 위험 평가 표: https://cmu-sei.github.io/secure-coding-standards/sei-cert-c-coding-standard/back-matter/gg-risk-assessments · https://cmu-sei.github.io/secure-coding-standards/sei-cert-cpp-coding-standard/back-matter/ee-risk-assessments (확인 2026-12-16)
- 감사 어휘: https://insights.sei.cmu.edu/library/static-analysis-alert-audits-lexicon-rules
