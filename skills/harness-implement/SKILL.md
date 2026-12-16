---
name: harness-implement
description: 구현 하네스 — `/harness-implement <CBRD-n>`. 심볼·키워드로 후보 함수 팩(implement_request.md)을 만들고 → plan.json(영역 판정·대안·바꿀 함수·관문 계약·TC) → **사용자 승인** → 코드 수정 → 게이트(범위·codestyle·-fsyntax-only·관문 짝) → TC/재현 → 자기 리뷰(`/harness-review` 로 내 diff) → PR 초안. "구현 하네스 돌려", "CBRD-n 구현 시작", "이 plan 으로 고쳐".
---

# /harness-implement <CBRD-n>

리뷰 하네스와 같은 규율: **도구가 컨텍스트를 고르고, LLM 은 계약된 산출물만 내고, 도구가 다시 판정한다.** 리뷰가 "지적에 근거가 있나"를 재면 구현은 **"있어야 할 자리인가(설계) · 깨뜨린 게 없나(게이트) · 내가 리뷰어면 뭐라 할까(자기 리뷰)"** 세 게이트다. 승인 지점 둘: **plan** 과 **PR**.

## 하지 않는 것 (먼저 읽는다)
- **plan 승인 전 코드 수정.** plan 밖 함수 수정(필요하면 plan 을 고쳐 다시 승인). 팩 밖 저장소 탐색으로 설계를 바꾸기(팩을 넓혀서 한다).
- **요청 없는 빌드·CTP·벤치.** 벤치 DB 에서 재현. 엔진 리포에 설계문서 커밋.
- **자기 리뷰 없이 ready PR.**
- 성능 작업에서: 프로파일 없이 원인 추측(시간 지도 먼저), 할당기·래치를 "빠르게" 하려는 시도(횟수와 수명 구조 먼저), 병렬 플랜에 직렬 단계 추가, 거시 벤치 합계만으로 판정, 위험 종류가 다른 변경을 이득이 작은데 한 PR 에 붙이기.

## S0. 준비
- **먼저 최신 develop 에서 재현한다**: `git fetch upstream develop && git checkout -B CBRD-n upstream/develop`(워킹트리 dirty 면 멈춘다) → 그 브랜치를 `goto CBRD-n` 으로 새로 빌드(크래시면 debug) → 이슈 재현을 돌려 재현 rev 와 결과를 사용자에게 보고한다. 재현되지 않으면 plan 으로 가지 않는다. 그 rev·설치본·결과·산출물은 plan 의 **`develop_repro`** 에 적는다 — 게이트가 rev 가 upstream/develop 커밋이면서 브랜치의 조상인지, 설치본 `BUILD_REV` 첫 줄이 같은 rev 인지 보고 `not-reproduced` 면 막는다(H-169; 재현할 증상이 없는 기능·성능 작업은 `not-applicable` + note).
- `projects/CBRD-n/설계문서.md` 가 있으면 그것이 입력(없고 불변조건·공유 자원을 건드릴 것 같으면 먼저 `design-doc`). 작은 버그(단일 모듈·불변조건 무관·바꿀 함수 ≤ 3)는 설계문서 없이 plan 으로 바로 간다 — **기본값**(2026-09-17).
- **기존 PR 의 리뷰 대응(재구현)이면**: 대상은 리뷰어가 마지막으로 말한 미해결 스레드다 — `review_threads --pr <PR>`(S1 의 `implement_pack --pr` 도 만든다)의 '대응 필요' 만 보고, 작성자가 마지막인 것(resolve 대기)은 뺀다. 지적 시점 커밋이 헤드와 다르면 이미 닫힌 것부터 가른다(`review-response` §1). 브랜치가 develop 과 CONFLICTING 이면 **머지 → 빌드 → 기존 검증(A/B·CTP) → 수정** 순서가 기본(머지 자체가 컴파일 오류·훅 재이식을 낳는다 — #7866). 로컬 브랜치가 원격과 갈라져 있으면(force-push 이력) `git branch -f <br> origin/<br>` 로 맞춘 뒤 시작한다.
- 손대는 모듈의 `AGENTS.md` + `dev4-ai-source/modules/<모듈>.md` §2·§3 를 읽는다 — 팩에도 불변조건이 들어가지만 §3(예비 이슈)은 사람이 봐야 한다(#144).

## S1. 팩
```bash
cd ~/dev/docs/dev4-review-workspace
python3 -m tools.harness.implement_pack --key CBRD-n --symbols fn1,fn2 --grep "ER_XXX,메시지 조각" [--files src/a.c]
python3 -m tools.harness.implement_pack --key CBRD-n --pr <PR>      # 리뷰 대응: '대응 필요' 스레드(리뷰어가 마지막)의 file:line 이 후보, 그 파일들로 제한. threads.md 도 산출
# → ~/dev/utils/harness-out/impl/CBRD-n/{implement_request[.batchN].md, codegraph.sqlite3, arch.json, manifest.json}
```
후보 함수 = ① 요청한 심볼의 **정의**(항상 전부) + ② 키워드 줄을 포함하는 함수(상한을 넘으면 ②만 잘림; 같은 디렉터리로 그래프 범위). `--files` 를 주면 후보는 그 파일들로 제한된다. 로그의 `정의를 못 찾은 심볼` 은 이름 오타·매크로 생성 함수(`EXPR_NUMERIC_BINOP_KERNEL` 류)다 — 그런 함수는 `--grep` 으로 잡는다. 키워드는 필드명·에러코드처럼 좁은 것만; `shareable`·`collation_flag` 같은 일반어는 파서까지 끌어온다. `implement_request*.md` 를 배치 순서대로 **전부** 읽는다. 팩 밖 코드는 "없음". 팩이 그래도 안 맞으면(리뷰 스레드가 파일:줄을 이미 주는 경우) 그 함수들을 소스에서 직접 읽되 **plan.changes 에 함수명을 전부 적는다** — 게이트의 범위 검사는 plan 기준이다.

## S1.5 구조 먼저 — 성능 작업이면 필수 (`structure.json`)
성능 작업(목적이 시간·처리량이거나, changes 에 성능규칙집 `rule_ids` 가 붙는 것)이면 **보이는 핫스팟을 고치기 전에 구조를 세운다**(#159) — 정본 [`harness/구조우선-성능작업.md`](../../harness/구조우선-성능작업.md) 「순서」 1~8(시간 지도·횟수·커버리지·병렬·수명·도착·미시 벤치·범위)대로 `structure.json`(스키마 `harness/schemas/structure.json`, 도구 `tools/perf/`)을 채운다.
`python3.11 -m tools.harness.structure_check <out>/structure.json --stage plan` 통과 후 S2 로. **plan 승인 때 이 표도 같이 보인다.**

## S2. plan.json (LLM) → 사용자 승인
**plan 을 쓰기 전에 `references/자가진화-규칙.md` 에서 해당 축의 규칙을 훑는다**(예: 수치 경계를 바꾸면 #003 동작표, 이슈 본문에 수정 스케치가 있으면 #007 — 2026-10-23). 단계별 요약은 아래 「자가진화 체크리스트」.
**NUMERIC 이 아니던 계산·비교·해시·변환을 NUMERIC 으로 바꾸는 plan 은 규칙 #118** — develop 대비 측정 계획을 `adverse_effects`(performance)에 넣고, 승인 요청에 `성능 변화 확인:` 을 달고, 측정에서 느려지면 그 수치와 함께 사용자에게 먼저 알린다(사용자 지시 2026-11-12). 게이트·리뷰 팩이 같은 함수에서 DOUBLE 경로를 지우고 NUMERIC 경로를 더한 diff 를 `⚠ NUMERIC 경로 전환` 으로 짚고, performance 항목이 없으면 게이트가 막는다(H-180).
스키마 `harness/schemas/plan.json`. 필수: 영역 판정 문장 · INV-1~5 각각 touched 여부와 이유 · Tier · 공유/격리(공유면 계약 3요소) · **대안 ≥ 2**(채택 표시) · `changes[]`(팩의 candidate 중에서만; 관문을 건드리면 `gate_contract` 필수; 성능 경로면 `rule_ids`) · `tests[]`(재현→기대) · `regression_risks` · **`adverse_effects`(악영향 검토, 아래)** · `needs_more_context`(비어 있지 않으면 S1 로 돌아가 팩을 넓힌다) · `questions`(닫힌 질문) · 성능 작업이면 `perf: true`(+ `structure` 경로) · **수명 있는 상태**(구조체 포인터 필드·캐시 항목·슬롯)를 더하면 `lifetime_state` 와 그 상태를 **놓는 자리 전수** `release_sites`(free·decache·retire·clear·destroy 호출부마다 released/cannot-attach/not-applicable — META-REVIEW PR#7658, H-33).
**근본 원인 — `root_cause`·`changes[].role`·`alternatives[].kind`**(사용자 지시 2026-12-16 "덧붙이지 말고 근본적 문제를 지적"): 결함 수정이면 원인 표를 먼저, 대안표는 그 원인을 고치는 방법들(구조안·제거안 행 포함) — 정본 [`harness/근본원인-우선.md`](../../harness/근본원인-우선.md), 게이트 ⑩(2027-01-16 까지 참고, 그 뒤 실패 — 사용자 결정 Q1).
> You own the design of the code you change. When the right fix is structural — the defect comes from how the code is built, not from the line where it shows — say so first and propose that fix in the plan; do not add a special case at the symptom. Make behavior changes only through an approved plan.

(바꾸는 코드의 설계는 네 책임이다 — 결함이 구조에서 오면 구조 수정을 먼저 plan 에 제안하고 증상 자리에 특례를 더하지 않는다, 동작 변경은 승인된 plan 으로만.)

**악영향 검토 — `adverse_effects`**(사용자 지시 2026-11-11, 등록부 #105): 채택안이 바꾸는 경로마다 목표 밖에서 생길 수 있는 해를 세 측면으로 적는다 — 무엇이 어디서 develop 의 무엇에서 무엇으로 바뀌고, 근거가 무엇인가.
- **정확성**: 같은 함수를 부르는 다른 호출자·다른 패스(PREPARE/실행, csql/드라이버, 부질의/맨 위)·다른 문장 종류에서 결과·오류가 바뀌는가.
- **성능**: 새로 생기거나 없어지는 일 — 스캔·정렬·물질화(파생 표·리스트 파일)·재컴파일·서버 왕복·락. **접기·단락·지름길을 막거나 바꾸면 그 지름길이 아끼던 일이 되살아난다**(CBRD-28019: 집합 연산을 접지 않게 하자 빈 갈래가 표를 끝까지 읽었다 — 20만 행).
- **호환**: 결과 열 제목·INTO 대입·오류 코드·플랜/trace 출력·XASL 캐시 키.
- 잴 수 있는 것은 **plan 승인 전에** 잰다 — develop 과 바꾼 꼴(구현 전이면 같은 모양의 기존 질의)을 CS 서버에서 `set trace on` 으로 돌려 readrows·fetch 를 비교한다(SA 의 `show trace` 는 NULL). 못 쟀으면 `measured: false` 와 이유. 판정 `blocking` 이 남으면 plan 을 고친다(implement_gate 가 막는다).
`python3 -c "import json,jsonschema;jsonschema.validate(json.load(open('<out>/plan.json')),json.load(open('harness/schemas/plan.json')))"` 로 스키마 통과 후, **plan 을 표로 요약해 사용자에게 보이고 승인·수정을 받는다.** 밖에서 보이는 동작이 바뀌면 끝에 `스펙 변화 확인:` 블록(#158). 승인 요청에는 (결함 수정이면) plan 표 앞에 **원인 표**, plan 표 아래 **악영향 표**(측면·어디서·전→후·근거·판정)를 둔다 — 해가 없으면 '없음' 과 그 근거를 쓴다. plan 을 고쳐 다시 승인받을 때도 이 표를 다시 낸다. 설계문서가 있으면 「아이디어」·「대안표」와 어긋나는 점을 명시. 승인 전엔 코드를 고치지 않는다.

## S3. 구현
- plan 의 `changes[]` 함수만 고친다. C 파일은 C 스타일(모던 C++ 관용구 금지), 성능규칙집은 **해당 축만**(핫패스일 때). 새 서버 요청은 3파일 계약(network.h·network_sr.c·network_interface_sr/cl).
- 주석은 "왜"를 적는다(리뷰 하네스가 `why` 를 요구하듯). 저수준(pgbuf/heap/MVCC)은 검증된 코드 재사용(규칙 자가진화 규칙 #154).
- **커밋 단위**: 리뷰 대응은 "지적 묶음 1커밋 + 성능 변경 1커밋" 처럼 나눈다. **헝크로 쪼개 커밋을 만들면(`git diff -U0` + `apply --cached`) 조각 커밋이 컴파일되지 않을 수 있다** — 쪼갠 커밋은 S4 의 `compile_check --commits` 로 각각 컴파일하거나, 편집 스크립트를 커밋 단위로 다시 적용해 만든다.
- TC: plan.tests 를 `cubrid-testcases(-private-ex)` 의 해당 카테고리 형식으로. shell TC 는 `write_ok "<케이스> : <무엇>"`.
  **sql·medium TC 도 룰북이 있다 — 쓰기 전에 읽는다**(사용자 지시 2026-12-09 "TC룰북 어디있는지 찾고 그것도 하네스에 좀 집어 넣어라", 계기: cubrid-testcases#4875 에서 봇이 헤더의 작은따옴표와 케이스 라벨 없음을 짚었다): 공개 리포 `cubrid-testcases` 의 `AGENTS.md` → `sql/AGENTS.md` → `sql/rules/test-perspectives.md`·`sql/rules/writing-rules.md`(medium 은 `medium/AGENTS.md` → `medium/rules/*`). 빠뜨리기 쉬운 것: `/** … */` 헤더 블록(이슈 키·무엇을 확인하나·`Coverage:` 목록), 케이스마다 `evaluate 'Case N: …';` 라벨, 블록 주석 안에 `'`·`?`·줄 끝 `;` 금지(#114), 기대값을 주석에 쓰지 않기. 기계로 보이는 줄은 claude-workspace `tools/ctp/tc_sql_lint.py <cases/x.sql>` 가 짚고 `tc_answer.sh` 가 답안을 만들 때 같이 돌린다.
  shell TC 는 **private-ex 룰북을 먼저 읽는다**(`shell/AGENTS.md` → `shell/rules/test-perspectives.md`·`writing-rules.md`): 새 버그 수정 TC 는 쓰는 날의 반기 디렉터리 `shell/_06_issues/_<yy>_<1|2>h/`, release·debug 둘 다 CTP, **버그 수정이면 수정 없는 develop NOK·수정 빌드 OK 를 TC PR 에**, SQL 만으로 되는 시나리오는 sql TC 로. **TC push 는 엔진 PR 의 TC Branch Sync 가 끝나 Draft TC PR 이 생긴 뒤**(규칙 #058, H-91). **TC 파일을 `tc/pr-<n>` 에 push 했으면 그 TC PR 의 본문·제목을 같이 갱신한다** — 봇 기본 본문·`Draft: TC changes for PR` 제목을 남기지 않는다(사용자 지시 2026-11-03, 정본 메모리 PR브랜치-규칙 §3, 머지 전 검사 `tools/merge_gate.py` 4)). 쓰는 법: [`references/TC-PR-본문.md`](../../references/TC-PR-본문.md).

## S3.5 성능 변형의 동치 증명 — 성능 변형이면 필수 (사용자 지시 2026-11-20)
같은 계산을 더 빠르게 다시 쓴 함수(SIMD·AoS→SoA·루프·분기 제거·표)는 **증명 → 벤치** 순서다(등록부 #208 — 2026-12-15 #169 중복에서 번호 바꿈). 정본 [`harness/동치검증-성능변형.md`](../../harness/동치검증-성능변형.md).
1. 병목: S1.5 시간 지도에서 자기 시간이 큰 함수 하나, 캐시 미스는 Cachegrind(SA).
2. 변형: 원래 함수는 두고 같은 시그니처로 쓴다 — plan `changes[].variant.kind`.
3. 증명: `python3 tools/equiv/cbmc_equiv.py run --case <dir>`(템플릿 `tools/equiv/template/example`) — 원래·변형 본문을 소스와 글자 대조한 뒤 CBMC(`--unwinding-assertions`).
   FAILED 면 `cex.txt` 의 입력으로 변형을 고친다(**3회** 넘으면 접고 반례와 함께 보고). SUCCESSFUL 이면 plan `variant.equiv` 에 케이스 경로.
4. 증명 대상이 아닌 성능 변경(새 알고리즘·구조·동작 변경, C 로 옮길 수 없는 함수)은 `variant_exempt` 에 이유와 대신 볼 것.
CBMC 는 사람이 설치한다(절차 문서 §설치). 없으면 도구가 rc 3 으로 알린다 — 그 PR 은 `variant_exempt` 에 "CBMC 미설치" 로 두지 않고 사용자에게 설치를 요청한다.

## S4. 게이트 (결정론)
```bash
python3 -m tools.harness.implement_gate --plan <out>/plan.json [--base HEAD|upstream/develop]
```
① 범위 — 바뀐 파일·함수 ⊆ plan.changes ② `codestyle.sh` 로 포맷 차이 0 ③ 컴파일 — `compile_commands.json` 이 있으면 `-fsyntax-only`, 없으면(goto 빌드 디렉터리는 비어 있다) **ninja 오브젝트 타깃으로 실제 컴파일** ④ 바뀐 함수의 **관문 카운트 불균형**이 있는데 `gate_contract` 가 없으면 실패 ⑤ **성능 작업이면 `structure.json`**(`structure_check --stage gate`: 도착 증거·미시 벤치 결과까지 채워져 있어야) ⑥ **수명 있는 상태 — 해제 경로 전수**: diff 가 구조체에 원시 포인터 필드를 더했거나 `lifetime_state` 가 있으면, 그래프가 뽑은 해제 경로 후보(놓는 이름 + 그 구조체를 쓰거나 새 필드를 만지는 함수) 하나하나가 `release_sites` 에 있어야 통과(`gate.json` `lifetime_candidates`). ⑦ **`develop_repro`**(H-169) ⑧ **NUMERIC 경로 전환**이면 performance 악영향 항목 필수(H-180) ⑨ **성능 변경(`rule_ids`)은 동치 증명**(`variant.equiv` 의 proof.json SUCCESSFUL·지금 본문과 같음) 또는 `variant_exempt`(S3.5) — 참고로 앞 상태를 `er_errid ()` 로 재고 `er_clear ()` 를 고르는 분기도 짚는다(H-181, 규칙 #120). ⑩ **근본 원인**(`root_cause` — 2027-01-16 까지 참고, 그 뒤 실패)과 참고 출력 덧붙이기 신호(`GATE OK⁺`)·GCC 경고 강화 diff — [`harness/근본원인-우선.md`](../../harness/근본원인-우선.md). 건너뛴 검사가 있으면 `GATE OK*` 로 찍힌다 — `*` 가 있으면 컴파일을 확인한 것이 아니다.
커밋을 나눴으면 **커밋마다** 컴파일: `python3 -m tools.harness.compile_check --commits <base>..<head>`(깨끗한 트리에서 커밋을 차례로 체크아웃해 그 커밋이 바꾼 파일만 굽고 원래 ref 로 돌아온다). 파일만 보려면 `--files a.c,b.cpp`. 실패 → 고치고 재실행(**재질의 상한 1회**; 두 번째도 실패면 사용자에게 상태 보고). 그다음 사용자 허락 하에 `goto CBRD-n` 빌드 → 재현 스크립트(`harness/templates/repro.sh`, `ServerSession`) → TC. **CTP 는 요청자 확인 후**(`review-testing`).
- 빌드는 `cubrid-build` 스킬대로 — 백그라운드면 `nohup bash ~/bin/goto.sh <br> release > log 2>&1 &`(`goto` 는 alias 라 nohup 이 못 찾는다, H-24). 실패해 `cubrid` 가 사라지면 고친 rev 로 다시 goto 하면 복구(H-01). 빌드 중엔 엔진 소스를 고치지 않는다.
- `cubrid server start` 를 **파이프로 받지 않는다**(데몬이 stdout 을 물어 안 끝난다 — `> file` 로, H-23).
- A/B 는 [`tools/ab/README.md`](../../tools/ab/README.md) — REF 고르기(`pick_ref.sh`: develop 조상·실행 의미 동일 후보), 정합 `ab_sa.sh`, 시간 `ab_time.sh` + `ab_summarize.py`, 벤치 볼륨이 이 develop 세대에서 열리지 않으면 결정적 합성 테이블. 성능 대안이 둘이면 **둘 다 빌드해 같은 계약으로 재고 나서 고른다**(추정으로 고르면 뒤집힌다).
- 기법별 미시 벤치는 [`tools/perf/README.md`](../../tools/perf/README.md) + 구조우선 「측정 규약」(교대 라운드·가장 불리한 짝·행 집합 대조, 거시 벤치 합계만으로 판단하지 않는다). 측정 뒤 `structure.json` 의 `plan_arrival.verified_by`·`mechanism_bench.result`·`residual` 을 채운다.
- CI 판독은 PR브랜치-규칙 §5 — **`Check TC PRs` 잡은 항상 제외**, 원인을 조사하지도 보고에 올리지도 않는다(사용자 지시 2026-09-30). 실제 문제는 `build/test_*`·`gha-ci`·`code-style`·`cppcheck` 만.

## S5. 자기 리뷰 → PR
1. 커밋(브랜치 확인 — detached 면 `git checkout -B CBRD-n HEAD` 먼저) → `git push origin CBRD-n` → **draft PR**(PR브랜치-규칙 §3: 본문 한국어, Purpose/Implementation/Remarks, 리뷰어 지정 안 함, `gh api PATCH` 로 본문).
   성능 PR 에 다른 DB 대비 측정이 있으면 그 수치는 **PR 본문의 절 하나**(`(머지 메시지에 넣지 않음)` 표시)에만 쓴다 — 코드 주석·커밋 메시지·머지 메시지·코멘트·답글에는 쓰지 않는다(사용자 지시 2026-10-27, 정본 claude-workspace `claude-workspace/hooks/참조DB-표기.md`, guard 규칙 9·10 이 막는다).
2. **`/harness-review <내 PR>`** 을 그대로 돈다. 🟡 이상이 나오면 게시하지 말고 고쳐 S4 부터(상한 2회). 자기 리뷰의 finding 은 PR 본문 Remarks 에 "자기 리뷰에서 걸러낸 것" 으로 한 줄 남긴다(무엇을 고쳤나). push 전엔 `python3 -m tools.harness.run full --pr <PR> --sha <로컬 rev> --base <머지 커밋>` 으로 **미push 커밋만의 팩**을 만들어 자기 리뷰한다(2026-09-30). 게이트는 `--commits base..head` 로 커밋마다 컴파일까지.
   기존 PR 이면 draft 전환·리뷰어 지정을 건드리지 않는다. 답글 초안(스레드별)·PR 본문 갱신분·resolve 요청은 `projects/CBRD-n/리뷰대응-YYYYMMDD/` 에 두고 **게시는 사용자 승인 후**(`review-response`).
3. 사용자 승인 후 draft 해제 — claude-workspace `tools/pr_ready.py <PR>`(dry-run → `--apply`)로 엔진 PR 과 바뀐 파일이 있는 TC PR 을 함께, 리뷰어·assignee 까지(정본 claude-workspace `skills/cubrid-pr/PR브랜치-규칙.md` §3 「draft 해제」, 2026-11-18). **해제 뒤 봇 리뷰를 기다려 대응한다**(사용자 지시 2026-12-04, 등록부 #197): claude-workspace `tools/bot_review_wait.py <PR> --with-tc`(백그라운드, 기본 20분 — greptile 요약·Codex `code_review` completed 까지)를 돌리고, 찍힌 봇 스레드마다 `review-response` 규약(결함 주장은 재현 → 수정 → 검증 → push → 답글 → 봇 스레드 resolve, 재현되지 않으면 근거와 함께 답글·resolve)으로 대응한 **뒤에** `run_all.py`(develop 과 충돌하면 그 브랜치만 먼저 맞춘다 — 2026-12-16 부터 CI 가 develop 을 합쳐 시험) — 봇 대응 push 가 먼저 단 런을 취소하지 않게. **머지는 엔진 PR 만 한다** — 엔진 PR 이 머지되면 봇이 TC PR(`tc/pr-<n>`)을 곧바로 머지한다(QA 공지 CUBRIDQA-1741, 2026-12-16 부터; 그 전의 "TC 먼저 머지하고 엔진 PR 을 곧바로" 는 대체됨). TC PR 을 머지·close 하지 않고, `tc/pr-<n>` 을 지우거나 force-push 하지 않으며, 낸 TC 변경을 빼려면 revert 커밋을 push 한다. TC PR 이 TC develop 과 충돌하면 엔진 PR 이 막힌다 — 「TC Merge Gate — Merge Blocked」 댓글대로(정본 PR브랜치-규칙 §5). 바꿀 TC 가 없는 리포의 Draft TC PR 은 **닫지 않고, 결정 요청·남은 일에도 넣지 않는다** — 사용자가 머지할 때 닫는다(사용자 지시 2026-11-10; 2026-12-16 부터 봇이 닫는다; 메모리 PR브랜치-규칙 §5; 2026-11-03 .50 PR#8378 에서 에이전트가 private-ex #4710 을 닫았다가 사용자 계정이 다시 열었다).
4. 기록: `record`(세션기록·staging 미수정 표기) + `agent-board`(카드 `[CBRD-n/PR#m]` 제목 갱신·worklog). 머지되면 `post-merge`.
5. **자가진화 루프** — `/self-evolution <PR>`(2026-10-23 사용자 지시, #161): 자기 리뷰 지적·검증 중 데인 것을 `references/자가진화-규칙.md` 의 `[자가진화 규칙 #NNN]` 으로, 기계로 막을 수 있는 것은 `claude-workspace/하네스-패치-대기열.md` 의 H-NN 으로. 최종 보고는 그 스킬의 출력 구조([기술 분석 및 라인/함수 단위 개선안] / [회고 및 자가진화 리포트]).

## 자가진화 체크리스트 (등록부 요약 — 원문은 references/자가진화-규칙.md)
단계에 들어갈 때 그 절만 훑는다. 줄마다 "이럴 때 → 이렇게" 이고, 근거·사례는 번호로 등록부에서 본다.
본문 단계에 이미 적힌 규칙(#003 #007 #058 #105 #114 #118 #120 #144 #154 #158 #159 #161 #197 #208)은 그 자리에 번호만 두었다.

### S0 준비·재현
- 크래시가 실패 꼴 하나(없는 점 표기 이름 등)로 보고됨 → 같은 자리를 NULL 로 만드는 실패 종류 전부를 스윕, 원인 문장도 그 전부로 (#107)
- 다른 머지에 가려 최신 develop 에서 재현 안 됨 → 가린 커밋을 찾아 gdb 장애 주입으로 재현, `develop_repro.note` 에 커밋·주입법 (#196)
- 동시 실행 크래시가 실행마다 다른 자리 → 첫 콜스택을 고치지 말고 debug 계측(스레드·포인터·해제 스택)으로 누가 놓았나부터. 계측은 로컬 전용 (#090)
- 이슈 전제가 develop 에서 반증돼 범위를 다시 정함 → 그 꼴의 실사용 빈도(TC·JOB·이슈)부터 세고, 낮으면 종결 + 지금 동작 고정 TC 를 권한다 (#047)
- 기존 PR 리뷰 대응 → 두 TC 리포 `tc/pr-<n>` PR 의 스레드도 모아 엔진 쪽과 같은 규율로 (#173)
- develop 을 머지했고 PR 이 분기마다 trace 문자열을 남김 → `git log -L :<함수>:<파일>` 로 새 return 분기마다 문자열이 놓이는지 본다 (#182)

### S2 plan — 범위
- 같은 함수·메커니즘의 다른 결함을 찾음, 또는 리뷰가 같은 자원의 남은 창을 짚음 → 이 PR 에 넣는 것이 기본. 다른 계열·큰 스펙 변화만 묻는다 (#145, #103)
- develop 동작을 결함이라 쓰려 함 → `cubrid-manual` 의 그 기능 절을 먼저 grep, 문서화된 동작이면 개선 안건으로 묻는다 (#061)
- LIMIT 질의를 범위에서 뺌 → ROWNUM·INST_NUM·ORDERBY_NUM·GROUPBY_NUM 과 안쪽 블록(NO_MERGE·UNION 갈래)까지 표로 develop 대조 (#060)
- 봇이 회귀 범위 밖 경로까지 고치라 함 → 회귀 전에도 같았나·정의된 값인가·끄면 잃는 비용을 먼저 재고, 하나라도 걸리면 범위 밖 + 이유 (#096)
- 뒤 단계가 다시 한다며 앞 단계를 없앰 → 뒤 단계의 실패·오류 삼킴 경로를 전수로 보고 동작표에. 범위가 넓어지면 팩 pitfalls 재대조 (#088)
- 대안이 밖에서 보이는 출력(진행·이벤트 로그 줄)을 없애거나 합침 → 문자열을 TC 리포·소스에서 grep 해 소비자를 비용 칸·스펙 변화에 (#089)
- 판정할 수 없을 때 '기존 값 유지' 를 대비책으로 → 그 값을 누가 무엇을 빼고 만들었는지 gdb 로 보고 그 꼴을 돌려 본다 (#166)

### S2 plan — 동작표·경계 (regression_risks·tests)
- 수치 변환·경계를 바꿈 → 동작표에 'develop 오류' 칸, ±inf 는 가장 먼 유한값과 같은 답·NaN 만 오류, 출력 함수면 JDBC 메시지 칸 (#003, #131)
- 범위를 검사한 값과 좁히는 값(반올림·변환 뒤)이 다름 → 경계 선택으로 안에 든다고 보장하거나 좁힐 값 자체를 검사 (#001)
- floor·ceil·버킷으로 끝나는 계산을 대조 → 무작위 격자만 쓰지 말고 경계를 정확히 밟는 입력과 ±1 을 head·base·정답 표로 (#104)
- NUMERIC 정규화·해시·자릿수에 기댐 → 음수 scale 열(`NUMERIC(38,-5)`)·38~40 자리 값을 tests 에. 공용 해시 출력은 바꾸지 않는다 (#119)
- 캐스트를 건너뛰는 지름길 → 코드셋 × 고정/가변 × 짧은 값 × 경계 정밀도 행렬로 단위 대조하고, 동치 주장도 그 안에서만 (#052)
- 상수 접기·형 검사가 식의 형을 바꿈 → 파생 표·뷰·CTE 를 각각 확인, 형은 csql 말고 JDBC(CTP sql)로 선언 형과 값을 함께 (#091)

### S2 plan — 생산자·관문·결정 위치
- 새 판정이 읽는 값(평행 열 목록·분류 enum·PT_NODE 공용 플래그·요약 비트) → 쓰는 자리를 전부 grep 해 생산자 표, 남도 쓰는 비트면 전용 비트 (#093, #102, #109, #135)
- 접기를 막는 표시를 더함 → 판정 함수 호출 자리 전부의 패스 순서표를 만들고 가장 이른 접기보다 앞에서 단다 (#108)
- 표시가 '소비자가 쓸 수 있을 때만' 을 뜻함 → 근사 조건 말고 소비자의 판정 함수를 그대로 부르고, 표시 ⇔ 사용을 단위 계약으로 (#028)
- 직렬 경계 처리를 병렬·배치로 옮김 → 방향(asc·desc) × 경계(찾음·못 찾음·리프 끝·빈 리프) 표로 직렬 분기와 짝짓고 단위 계약도 그 칸으로 (#170)
- 해시로 키를 만나게 하거나 비교 동등성을 바꿈 → 해시 자리 전수에 '비교가 같으면 해시도 같다' 표, 못 지키는 키는 한 관문에서 기존 경로로 (#034, #129)
- 서버 결정을 XASL 생성으로 옮기거나 서버가 XASL 필드를 바꿈 → 입력 출처표(누가 언제 채우나·동일성), 직렬화 산출물이 그 필드를 보면 생성 단계로 (#038, #040, #084)
- 빠른 길이 디스크 레코드 배치를 다시 계산 → 오프셋 계산을 기존 판독기와 같은 함수로 나누고 debug 에 기존 경로와 대조하는 assert (#071)
- 비교 규칙을 값 하나의 전순서로 바꾸거나 동률 선호를 넣음 → 옛 규칙 표(옮김·버림), 선호는 비용에 곱하는 몫, 규칙마다 단위 계약 (#069, #059)
- px 작업에서 도는 함수를 고침 → `->next` 순회가 형제 작업의 XASL 을 건드리는지 보고 받은 블록만 다루게 좁힌다 (#092)

### S2 plan — 수명·자원 (lifetime_state·gate_contract)
- 자원 누수를 고침 → 잡는 자원 전부(행) × 출구 전부(열) 표를 `gate_contract` 에 (#062)
- 캐시가 항목 안 값 포인터를 돌려줌 → realloc 배열 금지, 포인터가 언제까지 유효한지 `lifetime_state` 에, 두 값을 함께 쥐는 단위 케이스 (#044)
- 기존 정리 함수를 한 번 더 부르는 경로 → 닿는 정리 함수를 전수 감사하고 `MALLOC_CHECK_=3 MALLOC_PERTURB_=165` 서버로 그 경로를 돌린다 (#087)

### S2 plan — 악영향 (`adverse_effects`, #105 의 세부)
- 파서 재작성이 블록 꼴을 바꿈 → 맨 위·스칼라·EXISTS·IN·ANY·파생 표·뷰·CTE 자리마다 CS trace 대조, semi join 이 깨지는 자리는 하지 않는다 (#125)
- 재작성이 절을 다른 블록으로 옮기며 성질을 더함 → 문맥(일반·CREATE VIEW·파생 표·뒤 재작성) × 절 꼴 표로 tests, 칸마다 상수 아닌 쌍둥이 (#115)
- 접기를 '남기기' 로 바꿈 → 남긴 노드가 새로 받는 검사(ORDER BY·INTO·열 수·타입) 표, 오류가 되는 꼴은 전처럼 접는다 (#116)
- 접기 함수에 `goto end` 로 바로 가는 분기를 더함 → 일반 경로의 `or_next` 처리를 하는지, OR 첫·중간·끝 갈래와 HAVING·DML 로 대조 (#177)
- 건너뛰던 변환을 새 경로에도 검 → 합칠 수 없는 타입·리터럴 변환 실패·행 있음을 develop 과 돌려 '행 → 오류' 변화를 본다 (#176)
- 술어 모양을 바꿈(DNF·평탄화·OR 펼침) → 단락이 건너뛰던 실패 잎(0 나누기·CAST)이 평가되는지 WHERE·CASE·ON·SET 으로 대조 (#136)
- 기존 최적화 판정에 새 증명을 AND 로 붙임 → '모름' 을 내는 연산자가 develop 이 받던 꼴을 끄는지 `;plan detail` 로 대조 (#162)
- 스캔에 데이터 필터 항을 새로 붙임 → 커버링·루스 인덱스 스캔 꼴을 debug 로 돌린다(release 는 말없이 coverage 0) (#207)
- fallback(빠른 → 느린 경로)이 있음 → 넘기기 전 빠른 경로의 `er_set` 을 지우는지 반환 자리마다 표, LIMIT·EXISTS 뒤 오류 로그 확인 (#106)

### S3 구현
- 배치가 행 경로로 넘기던 경우를 직접 처리 → 행 경로가 그 경우에 읽는 입력(misc_operand·플래그·파라미터)을 전부 나열해 develop 대조 (#025)
- 플래너 추정을 다른 곳에서 다시 계산 → 클램프·NOT 보수·NULL 후처리를 같은 순서로 옮기고 경계값 단위 케이스 (#029)
- 직렬화 검증을 둠 → 읽는 쪽은 엮기에 필요한 것만 확인, 교차·왕복 비교는 스트림을 건넌 쪽에서 실제로 오가는 쌍으로 (#035, #036, #039)
- 오류를 조건부로 지움 → `er_errid_if_has_error ()` 로 재고, ER_INTERRUPTED 는 남긴다. 같은 파일의 같은 측정도 함께 맞춘다 (#120, #123)
- 리뷰가 가드를 assert 로 바꾸자 함 → 자리마다 타입이 컴파일·도메인으로 정해지나 데이터로 정해지나 적고, 데이터면 가드를 둔다 (#033)
- parser_walk_tree 검사 헬퍼에 질의 노드를 넘김 → `PT_LIST_WALK` 로 자식을 건너뛰는지 읽고 '참이어야 하는 입력' 하나로 확인 (#112)
- 실행 단위 상태를 읽는 함수를 내보냄 → 함수 안에서 이번 실행을 먼저 정하고, 계약 suite 에 '준비 없는 첫 호출' (#167)
- if/else if 갈래 하나를 고침 → 형제 갈래의 가드를 표로 놓고 한 갈래에만 빠진 0·NULL·범위 검사를 찾는다 (#171)
- 구조체·union 에 필드를 더함 → `ptype /o`·pahole 로 padding 구멍에 넣고, 커지면 증가분을 PR 본문에 (#143)
- DB_VALUE 를 담는 자리를 옮김 → 옛 자리의 정리 경로가 새 자리도 덮나 보고, 아니면 모든 출구에서 놓는다. 재현에 300바이트 VARCHAR (#184)
- 핫 루프의 비교 연산자를 헬퍼로 바꿈 → 흔한 경우를 루프 밖에서 가르고 release 디스어셈블로 분기 확인, A/B 이득이 없으면 넣지 않는다 (#130)
- 원인이 밖에 쓴 서술(JIRA·카드·PR·소스 노트)과 달라짐 → 묻지 않고 같은 작업에서 전부 고치고, 처음 의심이 틀린 근거를 적는다 (#183)

### S4 검증
- 모든 노드가 지나는 공용 함수의 가드를 완화 → 조건은 노드 자신의 상태 불일치로, PR 전에 디렉터리 단위(가능하면 sql 전체) CTP (#185)
- 스캔 방식 허용 조건을 좁힘 → 그 방식·힌트를 쓰는 기존 TC 전부를 develop·수정 빌드에서 `;plan` 과 함께 돌려 diff (#192)
- 비교 단계·규칙 정의를 넓히거나 좁힘 → 그 단계에 기대 통과한다고 기록된 TC 전부를 검증 목록에, 새로 같아지는 쌍마다 단위 계약 (#101)
- 가드·플랜 조건을 지움 → `git log -S` 로 도입 이슈의 기존 TC 를 찾아 `tc/pr-N` 에서 돌리고, 단언하던 trace·주석을 같은 PR 에서 (#128)
- 자료구조·분류 값 판정을 바꿈 → 그 꼴을 쓰는 기존 TC 를 grep 해 로컬로 돌리고, develop 머지 뒤 생산자 표를 다시 맞춘다 (#093, #102)
- 출력 형식(trace·plan·메시지)을 바꿈 → 옛 형식 정규식으로 TC 리포 세 곳의 답안·`.queryPlan` 을 한 번에 맞춘 뒤 push (#030)
- 바인드 위치·형을 바꿈 → MERGE·UPDATE·DELETE 의 나중 번역 경로를 debug 빌드에서 바인드로 돌린다 (#194)
- 길이 문턱 경로를 재현 → `repeat ()` 말고 압축 안 되는 값(SHA-512 이어 붙이기), gdb 로 실제 길이를 한 번 확인 (#066)
- debug abort 재현 → 판정은 서버 생존·추적기 덤프·coredump 파일로, 정리는 자동 재기동을 고려해 stop·deletedb 를 재시도 (#067)
- MVCC 헤더 상태 경로 → SA 말고 서버 모드 미커밋 INSERT·DELETE 로 만들고, 그 줄을 지난 횟수가 0 이 아님을 확인 (#072)
- 엔진 A/B 로 특정 경로를 잼 → 측정 전 debug 작은 표에서 dprintf 로 통과를 센다(`/*+ index */` 는 무시됨, 상수 타입 주의) (#132)
- 성능 처방(프리페치·특수화)이 효과 없어 보임 → 접기 전에 재프로파일로 넣은 명령이 실행되는지부터 (#048)
- `instructions:u` 로 판정 → 그래도 팔마다 `host_idle_guard.sh --wait`, 무관한 대조 모양을 같은 라운드에 (#050)
- DML 을 csql 로 반복 측정하며 rollback → `--no-auto-commit`, rollback 뒤 행 수 확인 (#051)

### S5 자기 리뷰·PR
- 자기 리뷰를 띄움 → 내 결론·설계 근거 말고 팩·preamble·단위 결과 경로만 넘긴다 (#010)
- 자기 리뷰에서 다시 짚을 것 → 정리 재호출 #087, fallback 오류 #106, 건너뛰던 변환 #176, 값 소유 이동 #184, 핫 커널 분기 #130, 본문 대조 #183
- 자기 리뷰가 '설계 질문' 을 냄(±inf 등 어긋남) → 본문에 적힌 의도를 근거로 남기지 말고 일관된 쪽으로 고치거나 묻는다 (#131)
- 빈 문자열을 경계·기본값으로 새로 만듦 → `oracle_style_empty_string=yes` 에서는 NULL 이 되니 그 모드 분기를 두고 그 모드로 동적 확인 (#163)
- PR 본문에 "같은 결함이 X 경로에도" → 그 입력이 그 경로에 실제로 닿는지(문법·호출자) 확인한 뒤 쓴다 (#008)
- PR 본문에 빠른 길의 적용 범위 → '대부분' 말고 대표 형태별 debug 계수로 적는다 (#073)
- PR 본문·답글에 "TC 에 더했다" → `tc/pr-<N>` 에서 `git grep` 으로 찾고, 없으면 더한 뒤 쓴다(`pr_refs` 가 일부 짚는다) (#133)
- 승인 생략으로 맡은 실행 → 중간 사고를 이유로 남은 게시·push 를 보류하지 않고 끝까지, 생긴 일은 보고에 사실로 (#198)

### TC
- 경계(상한·마지막 원소) TC → 경계 원소만 맞는 값, 나머지는 결과에 없는 값으로. 집계 한 행이면 `order by` 로 행도 출력 (#203)
- 바인드 값 결함 TC → CTP `$` 준비문과 SQL `PREPARE … USING` 을 둘 다, '수정 전에도 맞음' 라벨은 develop 실행으로 정한다 (#191)
- SQL 로 안 보이는 서버 자원 누수 → debug 서버 요청 끝 자원 추적기가 잡는 꼴로 develop NOK·수정 OK sql TC (#064)
- 오류 출구에서만 나는 결함 → 락 타임아웃 말고 결정론 오류(0 나누기 등)로 그 출구를 연다 (#065)
- 레코드 형식마다 갈라지는 경로 → debug 중단점으로 분기마다 지난 횟수를 세고, 0 이면 데이터를 더한다(MVCCID 는 열린 트랜잭션 안) (#086)
- 접기·단락 수정 → 거짓이 되는 시점(리터럴·의미 검사·파생 표·바인드)이 다른 꼴 전부, 꼴마다 상수 아닌 쌍둥이 (#110)
- 병렬 정렬 병합을 지나야 함 → ORDER BY 를 감싸지 말고 `INSERT … SELECT /*+ PARALLEL */ … ORDER BY` + COUNT·SUM, develop debug 에서 죽나 확인 (#121)
- expr_compile step 경로 계약·TC → `;plan detail`·trace 로 kernel_id 를 먼저 확인, base FAIL·head PASS 인 사례만 남긴다 (#174)
- 기존 TC 답안을 재블레싱 → 이슈 제목·머리 주석부터 읽고, 시험 대상이 그 접근 경로면 develop 플랜을 지키게 TC 를 고친다 (#070)
- 항상 참·거짓인 비결정 항 → `RAND ()` 는 정수다. 실수는 `DRAND ()`, 쓴 뒤 그 항만 SELECT 해 확인 (#206)
- TLA+ 를 요청받음 → 패스 순서·'보지 않는 것' 목록을 상수로 넣고, 고치기 전 판에서 위반을 기대하는 cfg 를 함께 돌린다 (#111, #117)

## 산출물 (`~/dev/utils/harness-out/impl/CBRD-n/`)
`implement_request*.md` · `codegraph.sqlite3`(plan 시점) · `arch.json` · `structure.json`(성능 작업) · `plan.json` · `gate.json` · `codegraph.after.sqlite3` · `manifest.json`

## 여러 에이전트로 쪼갤 때
**수집(팩 만들기·심볼 조회·로그 읽기)은 낮추고, plan 판정·자기 리뷰·게이트 해석은 유지**한다 —
[`harness/모델-선택.md`](../../harness/모델-선택.md). 띄울지의 기본값은 `harness-review` 「서브에이전트 구성」(Opus 일 때만, 그것도 병렬·대규모일 때만 사슬 — 사용자 결정 2026-10-27).
