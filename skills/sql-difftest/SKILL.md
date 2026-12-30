---
name: sql-difftest
description: 적대적 SQL 차분 테스트 — 같은 SQL 세트를 develop·PR·(머지) 빌드에 돌려 출력 차이로 결함·스펙 변경을 찾는다. 바인드 타입 회전·재사용·쓰레기 값·다중 세션 공유 플랜·시스템 파라미터 모드 on/off·세션 파라미터·실행 사이 스키마 변경·수명/메모리. "이거 develop 이랑 결과 같아?", "모드 켜고 끄면서 테스트해", "적대적으로 깨 봐", 타입·도메인·플랜 캐시·실행기 PR 리뷰에.
---

# 적대적 SQL 차분 테스트 (sql-difftest)

리뷰 대상 PR 의 답이 **develop 과 같은가**를 코드가 아니라 출력으로 확인한다. 같지 않은 곳이 지적의 재료이고, 같은 곳은 "검증했다" 의 근거다. 2026-10-07 PR#8022(바인드 도메인 해석) 리뷰에서 세트 A~D14 로 자리를 잡았다(축별로 실제 걸린 사례: `claude-workspace/projects/CBRD-27510/도메인해석-난이도테스트-20261007.md`).

**목표는 PR 을 뚫는 것이다**(사용자 지시 2026-10-12 .50: "적대적 테스트를 만들 때 develop 이 실패하는 케이스를 만들 필요는 없어"). 오라클 = **PR 안의 자기 일관성**(memo on/off·바인드 vs 리터럴·인덱스 vs 순차) + **develop 동일성**. develop 에서만 깨지는 모양은 "develop 선재" 한 줄 — TC·지적으로 만들지 않는다(별도 JIRA 는 사용자 결정). "실패하는 TC" 는 **PR 에서 실패하는 TC** 다(없으면 "없음"). (자가진화 규칙 #155)

도구: **`tools/difftest/`** — `difftest.sh`(여러 설치본 SA 실행·정규화·diff), `modes.sh`(파라미터 모드 묶음), `concurrent.sh`(동시 vs 단독 vs 재기동), `lifetime.sh`(RSS·plandump), `fuzz_gen.py`(무작위 바인드 생성기), `logic_oracle.py`(기준 빌드 없는 논리 오라클 — §2-1).

## 0. 준비 — 빌드 세 개, 볼륨 하나 또는 셋
- **기준 빌드**: PR 의 merge-base 를 품은 develop 리비전(비교 축의 파일이 그 사이에 바뀌지 않았는지 `git log <base>..<mb> -- <files>` 로 확인). **PR 빌드**: PR 헤드. 내 변경이 얹힌 **머지 빌드**가 있으면 셋째 — "내 변경이 PR 의 답을 바꾼 곳 없음" 을 함께 증명한다.
- 설치본마다 `databases/` 가 따로다. 값 비교는 설치본별 볼륨으로 충분하지만, **비용·플랜 수치 비교는 `-v` 로 같은 볼륨**을 써야 한다(힙 페이지 수가 다르면 비용이 어긋난다).
- SA(`csql -S`)는 떠 있는 서버와 충돌한다 → 먼저 `cubrid service stop`. **빌드가 끝나면 goto 가 그 설치본의 demodb 서버를 자동으로 띄운다**(2026-10-07 실측) — 빌드 직후엔 반드시 확인.
- **SA 재현의 conf 변경은 설치본 conf 편집이 아니라 `CUBRID_CONF_FILE=<사본>` + `CUBRID_DATABASES=<스크래치>`** 로(`;get` 으로 확인) — 설치본을 공유하는 JOB·CTP 와 부딪히지 않는다(배운것 PR#8196 16번). `modes.sh` 도 이 방식이다 — 모드마다 conf 사본을 `CUBRID_CONF_FILE` 로 넘기고 `;get` 으로 적용을 확인한다(설치본 conf 무편집, H-39). `difftest.sh -D <스크래치 databases>` 면 떠 있는 서버(다른 DB)와도 부딪히지 않는다.

## 1. 공격 축 — 한 세트에 하나씩, 실행 순서를 바꿔 가며
| 축 | 어떻게 | 판정 신호(무엇이 보이면 걸린 것인가) |
|---|---|---|
| **바인드 타입 회전** | 같은 PREPARE 를 INT → 문자열 → DOUBLE → INT → NULL → INT 로 재실행 | 재실행 결과의 타입·값이 앞선 실행의 타입을 따라간다(재사용 타입 잔존) |
| **같은 플랜, 다른 세션** | 같은 문장을 K 세션이 바인드 타입·키 범위만 달리 동시 실행 → 단독·재기동 단독과 diff | "누가 먼저 컴파일했나" 로 답이 바뀐다(세션 간 타입 누출) |
| **쓰레기·중의 값** | `'1.5.5'`, `' 12 '`, `'0x1F'`, `''`, `'NaN'`, `'일이삼'`, 300자, `B'1010'`, 날짜 리터럴, bigint 경계 — `fuzz_gen.py` | 변환 실패 행이 조용히 사라지거나, 0행↔오류가 바뀐다(스펙 변경 후보) |
| **해석 근거 없는 자리** | `?` 전부 NULL, `? + ?`, `NVL(?, ?)`, 바인드만 있는 UNION 열, `SUM(?)` | 내부 센티널 오류 코드(예: -1383)가 사용자에게 보인다 |
| **안 타는 가지 / 상수와 섞기** | `CASE WHEN a > ? THEN 1/? ELSE 0 END`, `NVL(a, ?)` 에 NULL 행 없음, `(PRIOR w) * ? + w * 2 - ? + 0.5` | 행 의존 가지 안 상수식이 미리 계산돼 안 탈 오류가 난다(변환은 미리 안 함) |
| **부작용 있는 상수** | 가지 안 `시리얼.NEXT_VALUE + ?`, `RANDOM() + ?`, `SYS_GUID()`, `SYSDATE + ?` — 값 대신 **횟수·DISTINCT 수·범위** 를 본다 | 시리얼 소비 횟수·DISTINCT 수가 행 수와 달라진다(선계산된 것) |
| **구조 조합** | 뷰(식 푸시다운·세션변수 읽는 뷰·GROUP BY/UNION 뷰), 계층 뷰 위 윈도우, 윈도우 뷰 위 CONNECT BY, 3단 서브쿼리, CTE+EXISTS, MERGE(DELETE 절·GROUP BY/윈도우 소스), INSERT…SELECT, 다중 VALUES, ON DUPLICATE KEY, REPLACE | 특정 구조에서만 로드·실행 오류(예: CONNECT BY + `?` 가진 파생 테이블) |
| **재컴파일 경로** | 같은 문장을 (a) 새 PREPARE→EXECUTE (b) `/*+ RECOMPILE */` 힌트 (c) PREPARE → 그 테이블 `ALTER ADD COLUMN`/`CREATE INDEX` → EXECUTE (d) `max_plan_cache_entries=0` 로 돌려 비교. (b)(c)는 **바인드 값을 아는 상태의 재컴파일**이라 첫 PREPARE 와 다른 스트림이 간다 | (a) 는 정상인데 (b)(c)(d) 에서만 다르다 |
| **리터럴 단독** | 바인드 없는 리터럴 문장(`SUM(NULL)`, `CAST(NULL AS …)` 인자)도 세트에 넣고 **raw diff 줄수**를 본다 — 짝 분류기는 리터럴 단독 diff 를 못 잡는다 | 짝 분류는 0 diff 인데 raw diff 줄수가 0 이 아니다 |
| **모드 on/off** | `modes.sh`: 기본 / oracle 호환 / concat·escape·normalization·string_max / `max_plan_cache_entries=0` / `max_plan_cache_clones=0` (+ `review-testing` §1-1 의 신호별 모드) | 모드에 따라 원인 오류 대신 내부 오류 코드, 오류 인자가 빈 문자열 |
| **세션 파라미터** | `SET NAMES`, `SET SYSTEM PARAMETERS`, 세션변수 `@v` 타입 바꿈(INT→'3'→2.5→NULL), 같은 PREPARE 유지 | 같은 PREPARE 결과가 바뀐 세션 값·타입을 PR 본문 의도와 다르게 따른다 |
| **실행 사이 스키마 변경** | 같은 PREPARE 두고 `ALTER TABLE MODIFY` 타입 변경·`CREATE INDEX`·`ADD COLUMN`·`UPDATE STATISTICS` | 재실행이 새 열 타입을 따라가지 않는다 |
| **특수 타입** | ENUM·SET·JSON·BIT VARYING·DATE/TIME/TIMESTAMP/DATETIME 교차, 날짜 산술, 인덱스 키 변환(10 / 10.0 / '10' / ' 10' / '1e1'), 바인드 IN(≤200개 — 자가진화 규칙 #151), `LIMIT ?, ?` | develop 과 다른 값·오류 |
| **수명·메모리** | `lifetime.sh`: 문장 1000개 PREPARE/EXECUTE×4/DEALLOCATE + 고유 문장 200개 × 6라운드, 오류 경로 600회 × 3 | RSS 가 1라운드 뒤에도 오른다, plandump churn 비정상 |
| **PL/Java** | `loadjava` + `CREATE FUNCTION` + PREPARE 로 인자 타입 확인 함수(`BigDecimal.scale()` 등) | 받는 인자 타입이 develop 과 다르다(`int` 원시 인자 NULL 은 설계 오류) |

## 2. 절차
1. **스키마 하나를 고정**한다(예: `t1` 8행 — INT·BIGINT·SHORT·FLOAT·DOUBLE·NUMERIC·MONETARY·CHAR·VARCHAR·BIT·DATE·TIME·TIMESTAMP·DATETIME·ENUM·JSON·SET·SEQUENCE + NULL 행 + 그룹 열). 세트 파일은 축 하나에 하나, 문장마다 `EXECUTE` 4~6회(타입 회전 + 재사용 + NULL).
2. `difftest.sh -o <out> -s <세트> dev=<기준> pr=<PR> [mg=<머지>]` → 세트별 `*_dev-pr.diff`. 머지 빌드는 PR 과 0 diff 여야 한다(난수 값 제외).
3. **diff 를 분류**한다 — 이게 산출물이다.
   - **PR 결함**: develop 정상 / PR 오류·오답, 재현이 바인드 값과 무관하면 🔴. 소스에서 raise 지점을 찾아 조건까지 적는다(예: `domain_plan_validate()` 엄격 검사).
   - **스펙 변경**: 둘 다 설명 가능한데 답이 다름(조용히 0행 → 오류, 결과 타입 변경). 🟡 "스펙 목록에 적어 달라".
   - **develop 결함을 PR 이 고침**: 리터럴·새 PREPARE 로 정답을 확인해 PR 이 맞음을 증명. ✅ — **게시는 사용자가 정한다**(2026-10-07: "8022 잘못인 것만 게시"). 문서에는 각주로 남긴다.
   - **develop 선재**(develop 에서만 깨지고 PR 과 무관): 위 「목표」대로 한 줄 — TC·지적으로 만들지 않는다.
   - **테스트 설계 오류**: 문법 미지원(`ROWS BETWEEN ? PRECEDING`, `SYS_CONNECT_BY_PATH(nm, ?)`, `PRIOR LEVEL`, `ORDER BY ?`, `GROUP BY ?`), csql 이 `EXECUTE … USING` 에 SET 리터럴을 못 받음, `int` 원시 인자 NULL, 같은 INSERT 반복의 유일키 위반. 고쳐서 다시 돌린다.
   - **비결정**: 난수·OID·시간 — 정규화하거나 성질(횟수·범위)로 비교.
4. **좁힌다**: 걸린 문장 하나를 변형 8~12개로(한 요소씩 빼 보기) — "되는 모양" 목록이 원인 지목과 TC 대조군이 된다.
   **보고·코멘트에 싣는 재현은 최소 테이블**이다(사용자 지시 2026-10-08). 테이블·조건을 하나씩 빼서 현상이 남는 가장 작은 모양을 쓰고, 별칭은 역할(`o` 바깥 / `i` inner)로, self join 은 꼭 필요할 때만, 부질의에만 나오는 표는 조인 대상이 아니라고(역할을) 적는다. 이슈·TC 원문 질의는 옮기지 않고 링크만 — 원문 세 테이블을 그대로 보여 주면 조인 순서부터 헷갈린다(PR#8114). (#153)
5. 동시성은 `concurrent.sh`, 모드는 `modes.sh`, 수명은 `lifetime.sh`. 세 가지 모두 **기준도 같은 방식으로** 돌려 develop 의 선재 결함과 가른다(동시 실행은 재기동 단독이 기준 — 캐시가 남은 단독은 이미 오염돼 있다).
6. 기록: 세트·출력·diff 는 `projects/<이슈>/repro/`, 결과는 `도메인해석-난이도테스트-<날짜>.md` 꼴의 표(축 / 재현 / PR 자기 일관성 / PR = develop / 판정 — develop 결함은 각주, 2026-10-12). 게시는 `review-response` 규약(초안 → 승인 → 인라인 또는 요약 코멘트, "왜 문제가 되는지" 포함).

## 2-1. 기준 빌드 없이 — 논리 오라클 (`tools/difftest/logic_oracle.py`)
빌드 간 diff 는 기준 빌드도 틀리면(선재 결함) 차이로 안 보인다. 이 도구는 **한 빌드의 답이 서로 맞물려야 하는 성질**로 오답·행 누락을 찾는다(사용자 승인 2026-11-04 "논리적으로 검증하는 하네스" → dev4 이관).
- **성질**: TLP — `count(where p) + count(where not p) + count(where p 가 UNKNOWN) = count(*)`, 세 분할의 sum·min·max 를 합치면 전체. NoREC — `count(*) where p = count(case when p then 1 end)`(오른쪽은 p 를 식으로만 평가해 인덱스·조건 이동이 끼지 않는다).
- **언제**: 기준 빌드가 없거나 너무 멀어 A/B 차이가 쏟아질 때(릴리스 전 전수 점검), 술어 평가·조인·부질의 변환·옵티마이저 재작성을 바꾼 PR 의 A/B 보강, debug 빌드로 오래 돌려 assert 까지 함께 볼 때.
- **실행**: `python3 tools/difftest/logic_oracle.py run --install <설치본> --db <버릴 DB> --seed N --n 300 --out <dir>`(SA — 그 DB 를 서비스 중인 서버가 있으면 거부) 또는 `--cs`(떠 있는 서버). 다른 설치본의 스크래치 DB 는 `--databases <dir>`. **표 `lo_r1..lo_r4` 를 지우고 만든다** — 버릴 DB 에서.
- **읽기**: 종료 코드 0 위반 없음 / 1 위반 / 2 실행 오류. 위반은 `<out>/lo_<seed>.violations.txt`(술어·질의). 위반 하나 = 술어 p 하나의 TLP·NoREC 불일치 → 그 p 를 §2-4 대로 최소 테이블로 줄이고, 옛 빌드로 돌려 선재인지 가른다(선재면 「목표」대로 한 줄). "건너뜀(오류)" 이 많으면 생성기가 문법을 벗어난 것 — 오류 문구로 생성기를 고친다(첫판은 ON 절 부질의 17건).
- 시드마다 표 데이터와 술어가 다르다 — 시드를 바꿔 여러 번. debug 빌드는 검사당 1초 남짓.
- **검증 이력**: 2026-11-04 .52 — develop `2ca10ed03` debug 위반 0 / 8-11 빌드 `9217b50ef` 600검사 위반 5(전부 외부 조인의 null 채움 쪽에 상관된 EXISTS/NOT EXISTS, 그 사이 고쳐진 결함) — 빌드 간 A/B 가 우연히 찾았던 결함을 기준 빌드 없이 잡았다.

## 2-2. 한 질의를 다시 읽히는 꼴로 — 변형 오라클 (`tools/difftest/forms.py`, 2026-12-30)
질의를 직접 실행한 행 수와, 같은 질의를 **뷰로 저장해 읽기 · 유도 테이블 · CTAS · prepare/execute · ORDER BY 를 뗀 이웃 질의를 바로 뒤에 실행**한 결과가 맞물리는지 본다. 기준 빌드가 필요 없다.
- **언제**: 질의 재작성·의미 검사·이름 해석·plan cache 를 고친 PR 은 고친 질의 꼴을 이 도구로 돌린다. 재작성이 트리에서 노드를 지우거나 옮기면, 직접 실행은 트리에 캐시된 표시로 맞게 나오고 문자열로 다시 읽히는 쪽(뷰 정의·plan cache 키)에서 틀린다.
- **실행**: `python3 tools/difftest/forms.py --install <설치본> --setup setup.sql --q "select …" [--q …] [--qfile f]` → 질의마다 `PASS`/`FAIL`(어긋난 꼴)/`CRASH`(csql 이 신호로 끝남)/`ERR`(직접 실행이 오류).
- **확인된 것**(2026-12-30): PR#9629 의 수정 전 헤드에서 리뷰어가 찾은 뷰 3행·plan cache 공유를 `FAIL view, prepared, neighbor` 로 잡고, develop 의 식 형태(`order by sum (c) + 1`, CBRD-29562 계열)도 FAIL 로 낸다. 근본 수정 시험판의 유도 테이블 크래시를 CRASH 로 찾았다.
- **한계**: LIMIT·ORDERBY_NUM 이 있으면 이웃 질의를 건너뛴다. 선택 목록에 같은 이름의 열이 둘이면 view·ctas 가 ERR — `--allow-err`.

## 3. 함정 (전부 실제로 데인 것, 2026-10-07)
- `csql -i -` 미지원 → 임시 파일. "Too many prepared statements" → 문장마다 `DEALLOCATE PREPARE`.
- 바인드 수 불일치는 조용히 다른 오류로 보인다 — 생성기가 `?` 를 세게 한다.
- 결과 블록 비교는 **라인 번호를 정규화**하면 매핑이 깨진다 — 문장별 비교는 "Result … Line N" 헤더 기준으로 블록을 잘라 쌍으로 비교한다.
- `grep -n 패턴 $f` 에서 `$f` 가 비면 stdin 을 기다리며 **영원히 멈춘다**(백그라운드 태스크가 그렇게 죽었다).
- 서버 생존은 `pgrep -x cub_server` + `/proc/<pid>/exe` 로 어느 설치본인지 본다.
- 공유 표에 누적하는 DML 은 동시 vs 단독 비교에서 그 블록을 뺀다. 세션마다 키 범위를 다르게.
- 모드 적용 여부는 출력으로 확인한다(`paramdump` 에 안 나오는 파라미터가 있다). `compat_numeric_division_scale` 은 deprecated.
- develop 의 재사용 결함 때문에 **단독 실행도 앞 문장 순서에 오염**된다 — "첫 실행이 다르다" 가 보이면 새 PREPARE 로 리터럴 대조부터.

## 자가진화 체크리스트 (등록부 요약 — 원문 references/자가진화-규칙.md)
축·절차를 고를 때 걸리는 줄만 본다. 「목표」 #155 · 최소 테이블 #153 · 메모리 상한 #151 은 위 본문에 있다.
- 두 빌드 결과(특히 부동소수 집계)를 비교하면 → 한 DB 를 두 빌드로 읽거나 같은 스크립트로 새로 만든 DB 둘로 (#026)
- 클라이언트 누수를 재현·판정하면 → csql `-i` 만 말고 같은 문장 핸들 반복(C API keep_statement·CCI execute 반복)으로도 (#042)
- 값만 바꿔 플랜을 비교하면 → 열 별칭은 캐시 키를 못 가른다: select 식·표 별칭·`/*+ recompile */` + 덤프의 sel (#045)
- 재계획·바인드 감시를 보면 → SA 덤프 수 말고 서버 모드 `show trace` 의 `Query Plan:` 유무, 리터럴·새 PREPARE 대조 (#056)
- DML 을 csql 로 반복하며 rollback 하면 → `--no-auto-commit`, rollback 뒤 행 수 확인 (#051)
- 큰 행·재배치·overflow 경로면 → `repeat()` 금지(압축됨), SHA-512 hex 이어 붙이기 + gdb 길이·`SHOW SLOTTED PAGE SLOTS` (#066, #076)
- 문자열 축에는 → 압축 문턱(255B)을 넘는 값(300B VARCHAR)도 넣는다 — nocopy 읽기도 버퍼를 새로 잡는다 (#184)
- 해시로 그룹·키를 만나게 하는 경로면 → 같은 값 다른 철자(콜레이션·scale·부호 0·JSON·타입 혼합)를 한 세트로 (#034)
- NUMERIC 정규화·해시·자릿수면 → 음수 scale 열(`NUMERIC(38,-5)`)·그 CAST·정수 38~40자리 값 (#119)
- 오류 출구 결함을 sql TC 로 막으면 → 락 대기 말고 결정론 오류(0 나누기 등)로 같은 출구를 연다 (#065)
- 동시 부하에서 위반이 나오면 → 드라이버 SQL 파일 공유·세션 격리·고아 프로세스부터 보고, 다시 재현될 때만 결함 (#077)
- 스토리지·인덱스·스캔 변경이면 → debug 서버 `data_buffer_size=16M` + 동시 DML·vacuum·병렬 읽기 축 (#079)
- '결과 불변' 빠른 길이면 → develop 이 UB 에 기대는 극단 인자(±Inf·NaN·INT64_MIN 등)를 정답·develop·head 한 표로 (#075)
- floor·ceil·버킷 계산이면 → 무작위 격자 말고 경계를 정확히 밟는 입력과 ±1 을 정답과 대조 (#104)
- 저장된 파생값(함수 인덱스 키·캐시 값)을 읽는 지름길이면 → 결과 도메인·세션 함수·키 모양·식 자리 네 축 (#082)
- 재작성기(범위 병합·접기·자동 파라미터화)를 바꾸면 → 같은 SQL 을 `max_plan_cache_entries=0` 판으로 한 번 더 (#095)
- 상수 접기·형 검사가 형을 바꾸면 → 파생 표·뷰·CTE 각각, 형은 드라이버(JDBC)로 선언 형과 값을 함께 (#091)
- 접기·단락을 TC 로 지키면 → 거짓이 되는 시점이 다른 꼴(리터럴 FALSE·중첩 집합·파생 표·바인드) + 비상수 쌍둥이 (#110)
- 접기 분기가 공용 꼬리로 바로 가면 → 그 술어를 OR 첫·중간·끝 갈래와 HAVING·UPDATE·DELETE 에 두고 대조 (#177)
- 파서 재작성이 절을 옮기면 → 일반 질의·CREATE VIEW·파생 표/CTE·뒤따르는 재작성 문맥마다 (#115)
- 술어 모양을 바꾸면(분배·평탄화·OR 펼침) → 단락이 건너뛰던 실패 잎(0 나누기·CAST)의 가드 꼴을 여러 자리에 (#136)
- 재작성 중 형 계산·접기를 새로 부르면 → 부질의 안 외부 조인 ON 이 상수 거짓/NULL 인 꼴 (#137)
- 건너뛰던 변환을 새 경로에 걸면 → 합칠 수 없는 타입·리터럴 변환 실패·행 있는 경우가 오류로 바뀌는지 (#176)
- 다시 파싱되는 저장 텍스트를 바꾸면 → 결과형마다 '뷰 값 = 직접 실행 값'(DOUBLE·LTZ·BIT·BIGINT 경계·NUMERIC·따옴표) (#175)
- 비상관 노드 실행 순서를 바꾸면 → 세션 변수·시리얼을 쓰는 유도 테이블 + 그것을 읽는 부질의 문장 (#181)
- 빠른 경로 → 느린 경로 fallback 이 있으면 → `LIMIT 1`·`EXISTS` 로 오류 행 앞에서 멈추고 서버 오류 로그 확인 (#106)
- 바인드 결함을 TC 로 지키면 → 드라이버 준비문과 `PREPARE/EXECUTE … USING` 둘 다, 라벨은 develop CTP 결과로 (#191)
- 바인드 위치·형을 바꾸면 → MERGE·UPDATE/DELETE 의 나중 번역 경로를 debug 에서 바인드로 (#194)
- 항상 참/거짓인 비결정 항이 필요하면 → `RAND()` 는 정수: `DRAND()` 나 부호 비교, 그 항만 SELECT 해 확인 (#206)
- 정밀도 계열 차이면 → 결함과 따로 모은다(FLOAT→DOUBLE 로 맞으면 정밀도), 단 p·NOT p 모순은 결함 (#156)
- 무작위 생성기 '차이 0' 을 근거로 쓰면 → 생성기가 이 PR 의 위험 꼴을 만드는지 보고, 아니면 문법 추가나 신뢰도 절에 적기 (#139)
