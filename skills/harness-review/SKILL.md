---
name: harness-review
description: 통합 리뷰 하네스 실행 — `/harness-review <PR번호>`. 코드+설계+성능 입력(review_request.md)을 만들고, 그것을 읽어 findings.json 을 쓰고, 판정·report.md·episodic 까지 한 번에. "하네스 돌려", "PR N 리뷰 하네스", "/harness-review 7937".
---

# /harness-review <PR>

인자: PR 번호 또는 PR 제목/브랜치/JIRA 키(`$ARGUMENTS`). 저장소는 `CUBRID/cubrid`.

## 0. 번호 확정
숫자가 아니면 `gh pr list -R CUBRID/cubrid --state open --search "<인자>" --json number,title,author -q '.[]|"\(.number) \(.title) \(.author.login)"'` 로 찾는다. 후보가 둘 이상이면 표로 보이고 사용자에게 고르게 한다(추측 금지). 0건이면 `--state all` 로 한 번 더.

## 절차 (LLM 호출 = 이 세션의 나 — 서브에이전트 사슬로 돌릴지는 아래 「서브에이전트 구성」)
1. **시작할 때 `references/자가진화-규칙.md` 에서 이 PR 이 건드린 축의 규칙을 먼저 훑는다**(2026-10-23). 그다음 `cd ~/dev/docs/dev4-review-workspace && python3 -m tools.harness.run full --pr <PR>` → 마지막 줄이 산출 디렉터리 `OUT`.
   **미push 커밋을 자기 리뷰**할 때는 `--sha <로컬 rev> --base <기준>`(기준 생략 시 upstream/develop; 머지 커밋을 주면 그 뒤 커밋만) — PR head 대신 로컬 리비전으로 팩을 만든다(2026-09-30). manifest 의 `local_head: true`.
2. `OUT/preamble.md`(공통 지시·의무 항목·finding 스키마)를 **한 번** 읽고, `OUT/review_request.batch<N>.md`(팩)를 **번호 순으로 전부** 읽는다(다른 파일은 열지 않는다 — 팩에 없는 코드는 "없음"). 배치가 하나면 자립 파일 `review_request.md` 하나다.
   손댄 모듈의 `dev4-ai-source/modules/<모듈>.md` §3(이미 규명된 함정)은 팩의 **`known pitfalls`** 절에 실린다(그 모듈 함수가 든 배치에만, 해소됨 항목은 첫 줄만). **예외**: 그 절이 상한으로 잘렸다고 적혀 있으면 그 노트의 §3 을 연다.
   배치가 많으면 **`OUT/batch_index.md` 를 먼저** 본다 — 배치별 파일·변경 함수 수와 **그룹 제안**(연속 배치를 주 파일로 묶은 것)이 있다. 어느 배치에 무엇이 들었는지 번호로 짐작하지 않는다. `manifest.json` 의 `codegraph_complete` 가 false 면 보고서에 적고 `codegraph_parse_quality`(파일별 파서가 잃은 함수 정의 수/전체)의 파일은 팩이 불완전할 수 있다고 본다.
   본문이 기대는 외부 사실은 `python3 -m tools.harness.pr_refs --pr <PR>` 로 한 번 확인한다 — 참조 PR 의 상태(미머지로 닫힌 것을 "포트했다" 고 적었나), 언급한 커밋 해시가 head 에 있나. 어긋나면 그 자체가 지적(`문서 제안` 또는 `설계 판정`)이다.
2-2. **TC PR 도 함께 리뷰한다**(사용자 지시 2026-11-20 "리뷰할때 tc 변경 사항 있으면 같이 리뷰하는거 잊지 말고 하네스에 넣어놔" — 계기: PR#8613 리뷰가 cubrid-testcases#4303 을 보지 않고 게시됐다).
   `run full` 의 `tc_pack` 노드가 두 TC 리포의 `tc/pr-<PR>` 을 `OUT/tc_pack.md`(본문·바뀐 파일·파일별 diff·결정론 점검)로 모으고 review_request 에 요약을 싣는다(단독: `python3 -m tools.harness.tc_pack --pr <PR>`). 바뀐 파일이 있는 TC PR 이 하나라도 있으면 리뷰를 끝내기 전에 읽는다 — 바뀐 파일 0 인 Draft 는 대상이 아니다.
   - 볼 것: ① 케이스가 엔진 변경을 실제로 지키나(바뀐 분기·경계에 닿나 — 규칙 #086, 결과 비교만으로 끝나지 않나) ② 수정 전 NOK·수정 후 OK 근거가 본문에 있나 ③ 답안만 바뀐 TC 는 바뀐 줄이 엔진 변경으로 설명되고 의도를 해치지 않나(정렬 5항목) ④ shell TC 는 private-ex 룰북(`shell/AGENTS.md` → `shell/rules/*.md`)과 대조, sql·medium TC 는 cubrid-testcases 룰북(`sql/AGENTS.md` → `sql/rules/*.md`, `medium/rules/*.md` — 헤더 블록·`Coverage:`·`evaluate` 라벨·블록 주석 금지 문자, 2026-12-09)과 대조 ⑤ 제목·본문 형식(`references/TC-PR-본문.md`), 실행 잔재(`.result`·`_temp_diff`) 커밋.
   - TC 지적은 finding 의 `file` 을 TC 리포 경로로, `repo` 에 TC 리포를 적고, 게시는 그 TC PR 에 `post_review --repo <TC 리포> --pr <TC PR>`. 서브에이전트 사슬이면 TC 가 있는 그룹을 하나 더 두거나(TC 가 크면) 가장 가까운 그룹의 판정 에이전트에게 `tc_pack.md` 를 함께 준다.
   - 보고서 §0 에 'TC' 한 줄(리뷰한 TC PR·지적 수, 없으면 "TC 변경 없음")을 둔다.
3. 지적을 `OUT/findings.json` 으로 쓴다 — 버그 지적의 원인 칸(`fix_level`·`root_cause`·`pattern_sites`)과 남의 PR 의 증상 자리 덧붙이기(`additive_patch` → `[설계 판정]` 으로 게시, 사용자 결정 2026-12-16 Q2)는 [`harness/근본원인-우선.md`](../../harness/근본원인-우선.md) 「리뷰에서」. **필드·필수 여부·쓰는 법의 정본은 preamble 의 지시 3~3-8 과 스키마 `harness/schemas/finding.json`** 이다(모든 지적에 `why`·`proposal`, 에러 우려는 확인(static/dynamic) 없이는 `question` — 사용자 지시 2026-09-17: 지적만 있고 결과가 없는 코멘트는 작성자가 우선순위를 판단할 수 없다. 재현 SQL 최소 테이블(#153)·suggestion 울타리 줄 맨 앞도 preamble 지시 3-1·3-2-1 에 있다). `findings.auto.json`(MEAS) 은 건드리지 않는다(러너가 합친다).
3-1. **단위 테스트 — 모든 PR 리뷰에 붙인다**(사용자 지시 2026-10-16 — "PR 을 리뷰할 때마다 단위 테스트를 진행") — `harness-unit` / `tools/harness/unitseam.py`, 목 허용, gha-ci 용 아님.
   - **(a) 회귀**: `run full` 의 `unit_regress` 가 `unit/` 에 쌓인 suite 중 이 PR 이 건드린 파일 것을 head/base 에 자동으로 돌린다. `[contract]` 회귀 후보·`[defect]` 재현 안 됨은 지적 후보로 본다.
   - **(b) 지적 확인**: 버그 가능성 🟡 이상은 게시 전에 동적으로 확인한다 — SQL 로 닿으면 `harness-repro`(SA), 함수 단위면 `harness-unit`. 결과는 finding `verification.method=dynamic`, `artifact=OUT/unit/<id>/`.
   - **(c) 계약 suite**: 지적이 없어도 이 PR 의 **핵심 신설·변경 함수 1~3개**에 `[contract]` 케이스(정상 경로 + 경계 1개 이상)를 만들어 `unit/<module>/<suite>/` 에 쌓는다 — 다음 PR 이 같은 파일을 건드리면 (a) 가 돌린다. 고르는 기준: 상태기계·판정 함수·경계 계산처럼 입력→출력이 정해지는 것, 서버 자원은 seam 으로 끊을 수 있는 것.
   - 보고서 §0 의 '리뷰 신뢰도' 에 단위 결과(suite 수·케이스 head/base·재현 여부)를 한 줄로 적는다. 단위로 못 닿는 지적은 그 이유(필요한 seam 이 너무 많음 등)를 적는다.
3-2. **TLA+ 모델 검사 — 동시성·상태기계 변경이면**(사용자 지시 2026-11-10, 하위 스킬 [`tla.md`](tla.md)를 연다) — `python3 tools/tla/tla_candidates.py --pr <PR>` 가 후보를 내면
   `tla/<모듈>/<이름>/` 의 명세를 쓰거나(이미 있으면 이 PR 판으로 맞춰) `tools/tla/tlc_run.py` 로 before(develop)·after(PR) 를 돌린다.
   before 위반·after 성립이면 §0 '리뷰 신뢰도' 에 한 줄(명세·범위·상태 수), after 가 위반하면 반례를 코드 경로로 옮겨 지적한다(`verification.method=model`, 재현되면 `dynamic`).
   후보인데 돌리지 않으면 그 이유를 §0 에 쓴다.
   동시성 명세의 after 성립을 근거로 쓰려면 코드 대조(tla.md §3-T, trace validation — 2026-11-17)까지 한다. 못 하면 §0 에 "모델 안에서만".
4. `python3 -m tools.harness.run full --pr <PR> --findings OUT/findings.json` → `findings.adjudicated.json`, `requery.json`, `report.md`.
5. `requery.json` 이 비어 있지 않으면 **한 번만** 그 항목을 다시 검토해 findings.json 을 고치고 4 를 재실행한다(그래도 inconclusive 면 보고서 "판정 보류"에 남긴다).
6. `report.md` 를 사람 말투(`references/글쓰기-말투.md` — 코멘트 초안도 같다)로 다듬되, **맨 앞에 `## 0. 먼저 알아야 할 것`** 을 둔다 — 항목의 정본은 `code-review` §5 표(9항목, #149 — 하네스 골격 report.md 에는 없다). 서브에이전트 사슬이면 synthesizer 의 `report.head.md` 를 검토·보완하고, 단일 세션이면 직접 쓴다. 그다음 `claude-workspace/projects/<JIRA>/리뷰보고서-PR<PR>.md`(비공개)에만 둔다 — 이 리포는 공개라 `examples/` 에 사본을 두지 않는다(2026-10-27: 공개 사본에 참조 구현 언급이 섞여 있었다). **게시는 하지 않는다** — 사용자에게 `comments.draft.md`(형식 정본: `tools/harness/post_review.py` 머리말) 초안을 보이고 승인 후 `post_review --draft` 로 인라인 게시 — 초안이 없는 지적이 있으면 도구가 게시를 거부한다.
   **전달물은 비공개 보고서와 게시한 인라인 코멘트다. 리뷰 전용 PR(7)은 사용자가 요청할 때만 만든다**(#150, 사용자 지시 2026-10-28 "리뷰 전용 PR 을 하네스에서 빼 줘 — 내가 요청하는 옵션으로"; 2026-10-08 의 '항상 만든다' 를 대체). 요청이 있으면 7 로 fork 에 draft PR 을 만들고 보고서 전문을 PR 본문에 넣어 그 링크를 건넨다. 본문은 `gh api -X PATCH repos/<내 fork>/pulls/<n> --input body.json` 으로 넣고 `gh pr view --json body` 로 줄 수를 확인한다(`gh pr edit --body-file` 은 Projects(classic) GraphQL 오류로 조용히 실패 — H-25). `function_notes` 는 요청이 없어도 모은다 — 보고서 §변경 지도의 원천이고, 지적의 `finding_ids` 를 넣어 두면 요청 시 주석에 `[지적 A1]` 로 찍힌다.
6-0-1. **lock-free·원자 연산 변경이 있으면**(팩의 「덧붙이기 신호」 절에 ⚠ lock-free 줄) 그 정확성을 단정하지 않는다 — 리뷰 본문에 "lock-free 변경(파일:줄)은 판단하지 않았다, 사람 확인이 필요하다" 를 적고, 그 변경만으로는 APPROVE 의 근거를 삼지 않는다(자가진화 #220, 사용자 결정 2026-12-30).
6-0. **결함이 없으면 approve**(사용자 지시 2026-11-20 "별 결함 없는 것들은 이제부터 그냥 approve 해 줘", 규칙 #169): 게시할 결함(🔴·🟡 버그 가능성·동작 변화 질문)이 0건이면 리뷰한 head 가 지금 head 인지 확인하고 `event=APPROVE` 로 게시한다(본문은 짧은 확인 요지). head 가 바뀌었으면 사이 커밋이 PR 자체 변경을 바꿨는지 먼저 본다. 결함이 하나라도 있으면 `COMMENT`. **TC PR 도 한 세트다**(규칙 #172, 사용자 지시 2026-11-26 "approve 할때 테스트케이스도 다 해줘"): 바뀐 파일이 있는 TC PR 은 TC 자체 결함이 없으면 엔진 PR 이 APPROVE 든 COMMENT 든 리뷰한 head 에 묶어(`commit_id`) APPROVE 하고(본문: 케이스가 엔진 변경의 어느 경로에 닿는지·결정성·엔진 PR 상태 — 사용자 결정 2026-11-27), TC 결함(PR 경로를 안 지남·답이 틀림·비결정·룰북 위반)은 그 TC PR 에 `post_review --repo <TC 리포> --pr <TC PR>` 로 COMMENT. 바뀐 파일 0 인 Draft TC PR 은 손대지 않는다.
6-1. **주석·TC 보강 제안은 게시하지 않는다**(사용자 지시 2026-11-04 "주석 보강 수준 TC보강 수준은 이제부터 앞으로도 달지 않는 것으로 해", #157 — 2026-10-27 의 '불일치·새 API 만 게시' 기준(#017)을 대체): `[주석 제안]`(`comment_basis: mismatch`·`new_api_contract` 포함)과 `[테스트 제안]` 은 비공개 보고서(지적 목록·'게시하지 않음' 절·변경 지도)에만 둔다. 게시는 결함·동작 변화와 사용자가 고른 설계 판정만. 옛 기준 원문: 게시 초안에 `[주석 제안]` 은 ① 지금 있는 주석이 코드·동작과 다를 때(`comment_basis: mismatch`) ② 이 PR 이 새 API 를 만들어 쓰임을 제한해야 할 때(`new_api_contract`)만 넣는다. 그 밖의 주석 제안은 게시하지 않는다 — 판정기가 `withheld` 로 빼고 게시 도구도 건너뛴다(보고서 '게시하지 않음' 절과 변경 지도에만 남는다).
7. **변경 지도·주석 PR(주석 PR 은 요청 시만)**: 리뷰 단계가 `function_notes` 를 냈으면 `OUT/function_notes.json` 으로 모아 두면 `report` 가 §변경 지도를 자동으로 깐다. **사용자가 리뷰 전용 PR 을 요청했을 때만** 읽기용 PR 을 연다
   `python3 -m tools.harness.annotate --pr <N> --head <sha> --notes OUT/function_notes.json --push --pr-create` (fork 안 draft, upstream 아님).
8. 기록: `record` 스킬(episodic 은 러너가 이미 적재).
9. **자가진화 루프** — `/self-evolution <PR>`(2026-10-23, #161): 이 리뷰가 잡은 결함 유형·놓칠 뻔한 것·하네스가 틀린 것을 `references/자가진화-규칙.md` 에 규칙으로, 기계로 막을 수 있는 것은 하네스 패치 대기열(H-NN)로.
10. **다른 리뷰어 대조 — 놓친 지적 반성**(사용자 지시 2026-11-03 "다른 사람 리뷰 보면서 타당해 보이면 우리는 왜 리뷰에서 그런 지적을 못했는지 반성하는 피드백 루프") —
   `python3 -m tools.harness.missed_review --pr <PR>` 를 실행한다 → `~/dev/utils/harness-out/missed/<PR>/missed.md`. 다른 리뷰어(사람·봇)의 스레드·리뷰 본문을 우리 findings·우리 스레드와 대조해
   `근처`·`같은 심볼`·`놓침 후보`·`요약` 으로 가르고, 그 자리가 우리 팩의 변경 함수 안이었나(`팩`)와 지적 시점 커밋(`시점`)을 적는다(기계 대조 — 같은 지적인지는 읽어서 확인).
   - 언제: ① 리뷰를 시작할 때(이미 달린 지적과 겹치지 않게 — 절차 3 의 중복 제거) ② **우리 리뷰를 게시한 뒤 다른 리뷰어가 새로 지적했을 때**(review-board 의 새 스레드, 리뷰 대응·머지 정리 때) — 반성은 ② 가 본체다.
   - `놓침 후보` 중 **타당한 것만** `references/놓친지적-반성.md` 에 항목을 append 한다: ① 지적 ② 타당성(확인 방법·결과) ③ **왜 놓쳤나** — `팩 밖`(팩이 그 코드를 싣지 않음) / `팩 안·판정 누락`(실렸는데 못 봄) / `규칙 없음` / `동적 확인 부족` / `리뷰 뒤 바뀐 코드` / `범위·스펙 판단 차이` 중 하나 + 한 줄 ④ 승격(규칙 #NNN · H-NN · 팩·프롬프트 변경 · 승격 안 함과 이유).
   - 지적 시점이 우리가 리뷰한 head 보다 앞이고 그 사이 고쳐졌으면 반성 대상이 아니다(표에 "리뷰 전 지적·고쳐짐" 으로 한 줄만). 타당하지 않은 지적도 근거를 한 줄 남긴다 — 다음 반박의 재료다.
   - 쌓인 항목은 `/self-evolution` 이 읽는다 — 같은 원인이 두 번이면 규칙으로, 팩·도구로 막을 수 있으면 대기열로.

## 자가진화 체크리스트 — 절차 (등록부 요약, 원문 references/자가진화-규칙.md)
판정 기준(축별)은 `code-review` 「자가진화 체크리스트 — 판정」 한 곳에 있다 — 판정·반증·gatekeeper 에이전트도 그 표를 본다. 여기는 절차 단계에 걸린 것만.
- 절차 1 시작: 손댄 디렉터리의 `AGENTS.md` → dev4-ai-source `modules/<모듈>.md` 를 먼저 읽는다 (#144, `code-review` §1)
- 절차 2 팩: 엔진이 가드·플랜 선택 조건을 지우면 그 줄을 들인 이슈(`git log -S`·blame)의 기존 TC 를 찾아 돌린다 (#128)
- 절차 2 팩: 리뷰 중 범위가 넓어지면 known pitfalls 를 새 범위의 함수·호출 대상과 다시 대조한다 (#088)
- 절차 2-2 TC: TC 판정 항목은 `code-review` 체크리스트 「TC 리뷰」 (#172, #187, #190, #199, #201, #203)
- 절차 3 지적: '결과 동일·오답 없음' 은 동적 확인 뒤에만 근거로 쓴다 — 판정기가 `result_same_unverified` 로 짚는다 (#141)
- 3-1(a): `unit_regress` 회귀 후보 → suite 모형(fixture·stub)이 이번 수정의 불변식과 맞는지 먼저, 어긋나면 suite 를 고친다 (#023)
- 3-1(b): 코드 모양에서 나온 범위 손실 지적은 도달 확인 뒤 게시 (#008), 해시·비트 제안은 단위 변이로 돌려 본 뒤 (#020)
- 3-1(b): 단위로만 확인한 지적 → SQL 로 닿는 쌍을 찾아 두 빌드로, 못 닿으면 `확인 결과(정적·단위 시험)` (#057)
- 3-1(b): PR 빌드를 못 만들면 merge-base 와 같은 캐시 설치본(base 대용) + unitseam, §0 에 나눠 적는다 (#195)
- 3-1(b): 재작성기 PR 은 `max_plan_cache_entries=0` 판도 (#095), 서버·`csql -S` 는 `MALLOC_CHECK_=3 MALLOC_PERTURB_=165` (#147)
- 3-1(c): 계약 suite 는 할당·해제 짝 전부(#063), '준비 없이 새 실행의 첫 호출'(#167), 플래너 후처리 경계값(#029)을 넣는다
- 3-1(c): step 경로를 지키는 케이스는 compiled program 줄로 꼴을 확인하고 base FAIL·head PASS 만 남긴다 (#174)
- 3-2 TLA: 수정이 기대는 순서와 '보지 않는 것' 항목은 상수로 넣고, 위반을 기대하는 cfg 도 함께 돌린다 (#111, #117)
- 서브에이전트: 합칠 지적들의 반증이 엇갈리면 한쪽을 고르지 않고 needs_judgment (#142 — `merge_check` 가 짚는다)
- 반증 단계: 호출자를 진입점까지 grep 하지 않은 '그 함수를 안 거친다' 약화는 하지 않는다 (#164)
- gatekeeper: 가드 통과를 예외 근거로 삼은 문장(#024), develop 비교가 중심인 코멘트(#155), 주석·테스트 제안 게시(#157)
- 절차 6 보고서: §0 신뢰도에 무작위 차분이 만들지 않는 꼴(#139), 발번 후보는 `jira_dupcheck` 결과를 근거로(#140)
- 절차 6 코멘트: 동적 수치는 셋업부터 완전한 ```sql 을 싣고, 적힌 그대로 한 번 더 돌린 기록을 남긴다 (#055)
- 절차 6 게시 직전: head 가 바뀌었으면 `git diff --stat` 으로 앵커 파일·SQL 경로를 보고, 걸리면 새 head 로 다시 재현 (#083)
- 절차 6 게시 직전: PR 의 리뷰를 다시 읽어 그사이 다른 리뷰어가 단 지적을 내 판정에 넣는다 (#199)
- 절차 8 기록: 게시하면 끝 — '작성자 대응 대기' 를 남은 일·현황에 올리지 않고 '리뷰 게시(추적 안 함)', 보드 리뷰중 해제 (#148)
- 절차 10: 리뷰한 PR 이 머지되면 우리 스레드 마지막 답의 후속·deferred 를 가르고 JIRA 키 확인, 없으면 dupcheck 뒤 묻는다 (#127)

## 서브에이전트 구성
기본값: 메인 세션 모델이 Opus·Fable 일 때만 아래 사슬을 쓸 수 있고(사용자 결정 2026-10-27, Fable 포함 — 사용자 결정 2026-12-30 "Fable일때도 돌리게 해": Opus 보다 위 등급 모델이 메인이면 반증·게시 전 점검·감사 사슬이 아예 돌지 않았다), 그 밖의 모델이면 단일 세션(절차 2~3 을 이 세션이 직접). 그때도 사슬은 배치 그룹이 여럿이라 병렬로 나눌 수 있거나 팩이 커서 한 세션이 다 못 볼 때만 띄우고, 몇 번의 도구 호출로 끝날 작은 PR 은 이 세션이 직접 한다(`harness/하네스-작성-규칙.md` S-05). 구성의 출발은 사용자 지시 2026-10-08 "서브에이전트를 여러 개 두고 감시 역할".
정의는 `agents/*.md`(링크 `tools/agent_link.sh` → `~/.claude/agents/`), 표와 흐름은 [`agents/README.md`](../../agents/README.md). 등급·강도·동시 실행 한도는 [`harness/모델-선택.md`](../../harness/모델-선택.md).
사슬일 때 절차 2~3 을 아래로 바꾼다 (메인 루프 = 나는 **승인·게시·사용자 대화만**):
1. `batch_index.md` 의 그룹 제안대로 그룹마다 **`harness-reviewer`(결함 판정 → `findings.<g>.json`)와 `harness-notes`(변경 지도 → `function_notes.<g>.json`)를 병렬로** 띄운다 — 판정은 **4개씩**(모델-선택 「한도」, `chunk_hint`), 변경 지도(sonnet·low)는 **2개씩** 따로(사용자 결정 2026-10-27 A+B: 판정 하나 35~42분 중 큰 몫이 함수 전수의 develop 전/후 읽기였다 — PR#8213). 판정 에이전트에게는 "function_notes 는 쓰지 않는다" 를 프롬프트에 적는다. 프롬프트에는 `OUT`·`preamble.md` 경로·배치 파일 목록·그룹 이름만(지시문을 복사하지 않는다, 자기 PR 이면 내 결론·설계 근거도 넘기지 않는다 — #010).
   `harness-pack-reader`(수집)는 **기본 생략**(B) — 판정 에이전트가 팩을 직접 깊게 읽어 관찰이 겹친다. 그룹이 크고(12배치 이상) 함수 경계가 자주 잘린 팩이거나, 판정 에이전트에게 미리 좁혀 줄 질문이 필요할 때만 먼저 띄운다(결과는 반환 메시지 → 메인 루프가 `observations.<g>.md` 로 저장).
2. 그룹마다 먼저 `python3 -m tools.harness.precheck --out OUT --findings OUT/findings.<g>.json` → `precheck.<g>.json`(판정기의 결정론 검사만, 1초 미만 — H-31), 그다음 `harness-refuter` 에 findings 와 precheck 경로 → `refute.<g>.json`. refuter 는 기계 검사를 다시 하지 않고 의미 판단(더 단순한 설명 등)만 한다.
2-1. 단위 테스트(절차 3-1)는 `harness-unit` 에 맡긴다.
3. `harness-synthesizer` → `OUT/findings.json`·`comments.draft.md`·`report.head.md`.
4. 절차 4~5(`--findings` 판정·requery) 는 그대로.
5. **`harness-gatekeeper`** 에 `comments.draft.md` 와 재현 스크립트 경로 → `gate.*.md`. 차단급이 있으면 고쳐서 다시 돌린다 — 게시하지 않는다.
6. 사용자 승인 → 게시(review-response 규약) → **`harness-auditor`** 로 기록·배운것·보드·환경 복원 점검 → 미완이면 처리.
에이전트는 이 대화를 보지 못한다: 입력은 파일 경로, 출력은 파일. `needs_judgment` 가 올라오면 그 항목만 내가 판정한다.

## 하지 않는 것
- 팩 밖 저장소 탐색(절차 2 의 예외 제외), 줄 번호 추측, 판정 없이 게시, CTP/벤치 실행(`review-testing` 으로 제안만).
