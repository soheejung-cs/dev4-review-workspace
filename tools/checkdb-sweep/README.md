# checkdb 자동화 (`tools/checkdb-sweep`)

저장 구조의 불일치(heap·B-tree·카탈로그·파일 추적기·클래스 이름표·B-tree 엔트리 ↔ heap)는 결과를 비교하는 CTP 답안으로 드러나지 않는다.
이 도구는 시험이 끝난 DB 와 부하·장애 뒤의 DB 에 `cubrid checkdb` 전 항목을 돌리고 판정해 원장에 남긴다. 엔진과 CTP·TC 의 판정·답안은 바꾸지 않는다.
JIRA: CBRD-28553(상위 CBRD-27931 「릴리스 전 검증 기법 도입」). 진행 기록은 `claude-workspace/projects/CBRD-28553/`(비공개).

| 도구 | 하는 일 | 상태 |
|---|---|---|
| `checkdb_run.sh` | DB 하나에 checkdb 두 번 — 기본 전 항목, 그리고 기본에서 빠지는 `--check-prev-link` — 을 돌려 판정 | 1주 ① (2026-12-02) |
| shell TC 정리 훅 | `deletedb` 를 가로채 지우기 직전에 `checkdb -S` | 1주 ② 예정 |
| suite 뒤 · 부하·장애 뒤 | CTP sql·medium 이 끝난 DB, 부하 중 `-C`·정지 뒤 `-S`·kill -9 → 재기동 뒤 `-S` | 2주 예정 |

## 실행
```bash
T=~/dev/docs/dev4-review-workspace/tools/checkdb-sweep/checkdb_run.sh
bash $T -S <db>                 # 서버가 꺼진 DB (기본)
bash $T -C <db>                 # 떠 있는 서버로 온라인 검사
bash $T -S --label <메모> --wait 3600 <db>   # 공용 잠금을 기다린다(다른 작업에 양보하는 sweep)
```
- 대상은 **활성 설치본**(`$CUBRID`)의 `databases.txt` 에 있는 DB. 다른 빌드는 `goto` 로 바꾼 뒤.
- `-S` 는 그 DB 의 서버가 떠 있으면 거절하고, `-C` 는 꺼져 있으면 거절한다 — 서버를 대신 내리거나 올리지 않는다.
- 공용 잠금(claude-workspace `tools/lib/envlock.sh`, H-05)을 쥔다 — 검사 도중 goto 빌드·CTP 가 서버를 내리거나 `$CUBRID` 를 바꾸지 못하게. 기본은 잠금이 잡혀 있으면 바로 rc 3, `--wait` 은 기다린다. 이미 잠금을 쥔 래퍼가 부르면 `ENVLOCK_HELD_BY` 가 넘어가 그대로 통과한다(`--no-lock` 도 있다).
- 고치는 옵션(`-r`·`--repair-prev-link`)은 쓰지 않는다 — DB 를 바꾸지 않는다.

## 판정
| 판정 | 조건 | 뜻 |
|---|---|---|
| `ok` | rc 0, 불일치 메시지 없음 | 정합 |
| `INCONSISTENT` | checkdb 가 "Some inconsistencies were detected" 를 냄(rc 1) | 저장 구조 불일치 — 오류 코드로 종류를 본다 |
| `ERROR` | 그 밖의 rc≠0 | DB 를 판정하지 못함(못 염·접속 실패·죽음) — 불일치가 아니다 |

- 오류 코드는 그 회가 **새로 더한** 로그 줄에서 ERROR 급만 센다: 유틸리티 로그 `$CUBRID/log/<db>_checkdb.err`, `-C` 면 서버 로그 `$CUBRID/log/server/<db>_latest.err` 도. `-544x1` 은 -544 한 번.
- 자주 볼 코드: -544~-546·-698~-703(`ER_LC_INCONSISTENT_BTREE_ENTRY_TYPE*`, B-tree 엔트리 ↔ heap), -68~-71(클래스 이름표), -39·-40·-605·-734·-1119·-1120(파일 추적기·할당), -541~-543(디스크 헤더), -597·-598(heap 페이지 수), -1427(heap best space), -1135(`ER_BTREE_CORRUPT_PREV_LINK`, `--check-prev-link` 회).
- `-C` 와 `-S` 가 다르면 `-S` 가 기준이다 — `-C` 만의 보고는 동시 갱신에 따른 온라인 검사 오탐 후보로 따로 센다.

## 결과
`$CHECKDB_OUT`(기본 `~/dev/scratch/checkdb-sweep`):
- `ledger.tsv` — 한 회 한 줄: 시각·DB·모드·검사(all|prev-link)·rc·초·판정·오류 코드·설치본 rev·라벨·실행 디렉터리.
- `runs/<시각>-<db>-<모드>/` — 회마다 `<검사>.out`(checkdb 출력), `<검사>.client.err`·`<검사>.server.err`(그 회가 더한 로그 줄).

## 확인한 것 (2026-12-02 .52, develop 987489992 debug)
- 판정 세 갈래를 실제로 냈다:
  - `ok` — 새 DB·demodb(`-C`).
  - `ERROR` — 없는 DB(-676·-116), 저장 형식이 맞지 않는 옛 벤치 DB(-86·-113, develop 9ce280881 의 형식 변경 이전 볼륨).
  - `INCONSISTENT` — 버린 DB 에서 heap 행 한 바이트(인덱스 키 `K000500` → `X000500`)를 바꾸자 기본 검사가 -544 를 냈다("B+tree key 'X000500' entry for object OID … was not found on B+tree"). `--check-prev-link` 는 ok — 그 검사는 B-tree 페이지 사슬만 본다.
- 비용 — 합성 DB(1M 행 + 300k 행, 인덱스 6개, 3.5GB, debug, 호스트 loadavg 300~430 이라 참고값): 전 항목 `-S` 296초, `--check-prev-link` 5.6초.
  항목별로 따로 돌리면 `--check-btree-entries`(엔트리 ↔ heap) 364초, 나머지 다섯은 4~13초(대부분 SA 기동 2~4초). **비용은 거의 전부 B-tree 엔트리 ↔ heap 대조다** — 작은 TC DB 는 몇 초, 큰 DB 에서는 이 항목을 따로 다룰지(정지 뒤 한 번만 등) 정해야 한다.
- **CTP·shell TC·goto 빌드·벤치와 함께 돌리지 않는다** — 잠금이 막지만, 잠금을 쓰지 않는 옛 스크립트가 있을 수 있다.
