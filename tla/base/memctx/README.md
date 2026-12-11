# memctx — 질의 수명 메모리 컨텍스트(1단계)의 수명·창·런 할당기

- 이슈: CBRD-28848 1단계(엔진 브랜치 `CBRD-28848`, PR 전 로컬). **after = `3ca889a4b`**(TYPE_CONSTANT 평평한 도메인 규칙 + `set_tform_disk_set ()` 언팩 가드),
  **before = `59f29ae3b`**(둘 다 없음 — CTP `bug_bts_7769` debug 코어의 바이너리). 2026-12-12 (.50), 사용자(메인 세션) 요청.
- 대상 함수(3ca889a4b): `memory_context.{h,c}` 전부(컨텍스트 트리·ROW/GENERAL 할당·reset·delete·블록 캐시·pending·trim·범위 런 할당기·집계),
  `db_private_alloc/realloc/free ()`(memory_alloc.c 라우팅), `qexec_execute_query ()`(실행 컨텍스트), `scan_memctx_start/close/is_current ()`,
  `eval_data_filter ()` 창·`eval_row_ctx_regu_ok ()` 적격 판정, `set_tform_disk_set ()` 가드, `expr_batch_plan_build/free ()`·`eb_plan_alloc ()`·`eb_grow ()`.
- 명세 둘(1단계는 스레드 격리라 수명 규칙은 한 스레드 상태기계, 스레드가 공유하는 것은 범위 런 할당기와 서버 합계뿐):
  - `MemCtxLifetime.tla` — 한 스레드: 컨텍스트 트리·현재 컨텍스트 전환(창)·값의 주인과 수명·중첩 실행·오류/예외 출구·plan 컨텍스트.
  - `MemCtxBackend.tla` — 스레드 2개: 범위(슬롯)·런 종류·자유 목록(뮤텍스 한 구간)·병합·스레드 캐시·pending·flush·trim·집계·늦은 해제.
- 실행(dev4 루트에서, 측정 코어를 피해 `taskset -c 24-27`):
  ```
  python3 tools/tla/tlc_run.py tla/base/memctx/MemCtxLifetime.tla --config tla/base/memctx/lifetime_before.cfg --expect violation
  python3 tools/tla/tlc_run.py tla/base/memctx/MemCtxLifetime.tla --config tla/base/memctx/lifetime_after.cfg  --expect ok
  python3 tools/tla/tlc_run.py tla/base/memctx/MemCtxBackend.tla  --config tla/base/memctx/backend.cfg --expect ok --workers 4
  ```
  나머지 cfg 의 기대 판정은 아래 결과 표.

## MemCtxLifetime — 무엇을 모델로 했나
`qexec_execute_query ()`(실행 컨텍스트 E1) 하나가 중첩 루프 조인을 돈다: 바깥 스캔 O·안쪽 스캔 I 는 데이터 필터가 적격이면 스캔 컨텍스트(GENERAL)와
행 컨텍스트(ROW)를 받고, 바깥 힙 스캔은 page batch plan 컨텍스트 P(E1 의 자식)를 만들 수 있다. 안쪽 행의 투영에서 저장 프로시저 문장이
중첩 `qexec_execute_query ()`(E2, 스캔 N 과 행 컨텍스트)로 최대 MaxNest 번, 같은 XASL 클론으로 돈다.
초기 상태가 고르는 것: 안쪽 필터의 피연산자 집합(`ops` ⊆ {평평한 속성, 평평한 산술, 컬렉션 도메인 TYPE_CONSTANT(바깥 행 컬럼), DB_TYPE_NULL 도메인
TYPE_CONSTANT(실행 때 컬렉션), 계획 상수 컬렉션}의 모든 부분집합), 바깥 필터 적격 여부, plan 유무, plan 배열이 1 MiB 를 넘는지.
걸음마다 고르는 것: 컨텍스트 생성 실패(스캔·행·plan), 값이 bypass(>1 MiB)·realloc 이사로 private 힙에 가는지, 행 사이의 오류/인터럽트, (EXC 일 때) C++ 예외.
값의 메모리 자리는 "private 힙" 또는 "컨텍스트 c 의 serial s 판, reset 세대 e" — ROW reset 은 세대를, delete 는 판을 끝낸다. 그 뒤에 값을 **읽으면**(원소 비교, 컬렉션의
깊은 clear) 해제 뒤 사용이고, 평평한 값의 늦은 clear 는 주소로 하는 free(ROW 면 무동작)라 읽지 않는다.

| 모델 행동 | 코드 (3ca889a4b; before 차이는 59f29ae3b) |
|---|---|
| `ExecBegin` / `ExecEnd` | query_executor.c:28310-28336 — `memctx_init (&exec_ctx)`(memory_context.c:989-1005, `memctx_setup` :951-978 serial ++ :963, live ++ :977), query = exec, current = NULL :28317-28318 / scope_exit: `memctx_delete (&exec_ctx)` :28324, `assert (live_contexts == before)` :28327, query·current 복원 :28328-28329, 바깥이면 `memctx_thread_trim` :28330-28335. 예외 출구(`unwind1`)도 같은 scope_exit |
| `OuterOpen` / `InnerOpen` / `NestOpen` | scan_start_scan → scan_manager.c:4778 `scan_memctx_start ()` :712-762 — 이미 있고 현재 실행 것(`scan_memctx_is_current` :694-697: 주소 + serial)이면 그대로(재스캔), 아니면 잊고 :728-731, 적격 판정은 열 때 한 번 :737-744, scan(GENERAL) :747 → row(ROW) :752, row 실패면 scan 을 지움 :753-757 |
| `OpOk` (적격) | query_evaluator.c:3419-3471 `eval_row_ctx_regu_ok ()` — TYPE_CONSTANT 는 xasl 없고 **도메인이 평평할 때만** :3437-3450(3ca889a4b 가 더한 :3443-3448; 59f29ae3b :3430-3437 은 도메인을 안 봄). 평평한 타입 :3322-3353(DB_TYPE_NULL 포함) |
| `PlanBuild` | expr_batch.c:4238-4250 — `ts->query` 아래 `memctx_create ("expr_batch_plan")`, plan 자체도 그 안 :4241. 배열: `eb_plan_alloc ()` :912-927(bypass 초과는 private 힙 :915·:926), `eb_grow ()` :930-957 의 `db_private_realloc` :947 → memory_alloc.c:618-630(1 MiB 넘으면 private 힙으로 이사하고 원래 청크는 `memctx_free`) |
| `OuterNext` | 바깥 행의 `eval_data_filter ()`(reset·전환·평가·복귀 — 아래 Inner* 와 같은 줄) 뒤 `fetch_val_list ()` :3669-3680. 이전 행 컬렉션의 clear 는 attr cache 의 다음 읽기(`pr_clear_value` → set_free 가 원소를 걷는다) |
| `InnerEnter` | query_evaluator.c:3599 `heap_attrinfo_read_dbvalues_lazy ()`(이전 행 속성 값 clear — rewind **전**), :3640-3648 `memctx_reset (row_ctx)`(memory_context.h:368-380) + `saved_ctx = memctx_thread_switch (row_ctx)`(h:383-390) |
| `InnerEval` | :3649-3656 평가 — 할당은 `db_private_alloc ()` memory_alloc.c:468-476(current 가 있고 heap 0 아니면 컨텍스트, bypass 는 거절돼 private 힙). 산술 노드 이전 값 clear fetch.c:659·:1498(rewind **뒤**, 주소로 free → ROW 무동작). 바깥 컬렉션 첫 접근 `eval_some_eval` :711 → `set_get_setobj` :723 → set_object.c:2181-2188 → `set_tform_disk_set ()` :2116-2136(3ca889a4b 가드 :2122-2135: current 를 끄고 `or_get_set`; 59f29ae3b :2114 는 가드 없음) |
| `InnerThrow` / `NestThrow` | 평가에서 C++ 예외 — :3657-3660 의 복귀를 건너뜀(창에 scope_exit 없음). 코드에는 실행기 위에 catch 가 없어 실제로는 서버가 끝난다(EXC 는 가정) |
| `InnerExit` | :3657-3660 `memctx_thread_switch (row_ctx->ts, saved_ctx)` — V_ERROR 여도 지나간다(조기 return 없음) |
| `InnerNext` / `OuterProj` | 창 밖에서 바깥 컬렉션을 읽음(투영·키 범위·`qexec_end_one_iteration`) — 첫 접근이면 private 힙에 언팩 |
| `InnerDone` | scan_manager.c:5173 `scan_end_scan ()` — 행 컨텍스트 reset 없음(감사 §3) |
| `Err` | 행 사이 오류·인터럽트 → query_executor.c:28488-28525 → `qexec_clear_xasl ()` :28522 |
| `CloseO` / `CloseI` / `NestClose` | `qexec_clear_xasl` → scan_manager.c:5581 → `scan_memctx_close ()` :773-793 — 현재 실행 것만 delete :781-785, 아니면 잊음 |
| `Clear` | query_executor.c:2396-2397·:2481 `heap_attrinfo_end ()`(스캔 닫은 **뒤** — scan_manager.c:5198), 노드 값 clear |
| `ClearPlan` | query_executor.c:2310 → scan_manager.c:10207-10225 `scan_batch_keep_free ()` → :10142-10157 → expr_batch.c:4370-4422 `expr_batch_plan_free ()` — 컨텍스트가 있으면 남의 표현(reprs)만 하나씩 놓고 :4389-4399 `memctx_delete (ctx)` :4400; 없으면 배열마다 free :4403-4421 |
| `NestBegin`…`NestEnd` | 같은 `qexec_execute_query ()` 의 중첩 호출(E2): saved_query = E1 이라 trim 없음 :28330 |
| `DeleteCtx` | memory_context.c:1149-1233 `memctx_delete ()` — 자식 먼저 :1167-1170, current 면 NULL(debug 는 `memctx_check_failed`) :1173-1181, query 면 NULL :1182-1185, live -- :1215 |

## MemCtxBackend — 무엇을 모델로 했나
범위 = NSlots 슬롯. 런 = [시작 슬롯, 길이, 종류]. 헤더는 첫 슬롯(`memctx_block_of ()` 가 포인터를 슬롯 경계로 내림), 런은 처음 쓴 종류를 평생 유지.
스레드는 질의(바깥 실행 + 중첩 1단계)를 돌며 컨텍스트로 런을 받고(`GetLocal`/`GetGlobal`) 놓는다(`Put` — reset·큰 청크 free·delete 는 모두 이것의 연속).
범위로 돌아가는 런은 두 걸음(MADV_DONTNEED → 잠금 아래 push), 바깥 실행 끝은 trim(pending 전부 반환) 뒤 집계 flush. 늦은 해제(`LateFree`)는 **어느 스레드든, 언제든**
놓인 ROW 런의 시작 슬롯 헤더를 읽는다 — memory_context.h:37-39 의 계약("a late free of a row value … always finds a ROW header and does nothing")과
`memctx_global_put ()` 주석 :575-578("finds MEMCTX_KIND_NONE"), expr_compile.c:8765-8767("may be cached by now or serve another context")이 기대는 그 경로.
크기 단위는 슬롯(64 KiB): 코드 값은 Cap 16(1 MiB)·MaxRun 17·FlushHi 1024(64 MiB)·Batch 16(1 MiB), 모델은 Cap 1·MaxRun 2·FlushHi 2(→1)·Batch 2·범위 4.

| 모델 행동 | 코드 (3ca889a4b memory_context.c) |
|---|---|
| `GetLocal` | `memctx_block_get ()` :728-778 — 정확한 종류·길이의 kept :739-743, 없으면 pending :744-748, 집계 :750-754, 헤더 :765-773 |
| `GetGlobal` | :757 → `memctx_global_get ()` :518-573 한 임계 구역(:528-571) — 정확한 길이부터 더 긴 것 :530-549(나머지는 되돌림 :567-570), 새 슬롯 :551-557, 없으면 그 종류만 `memctx_coalesce ()` :464-512 하고 다시 :558-562, 그래도 없으면 NULL(호출자는 private 힙) |
| `Put` | `memctx_block_put ()` :785-828 — 17 슬롯 초과는 즉시 반환 :795-800, cap 안이면 kept :813-819, 아니면 pending :821-823, 64 MiB 넘으면 `memctx_flush_pending (…, 32 MiB)` :824-827(긴 것·오래된 것부터 :686-715) |
| `RetMadv` / `RetPush` | `memctx_return_runs ()` :637-671 — 잠금 밖 MADV_DONTNEED :653-662(헤더도 0), 잠금 아래 종류별 push :664-670 |
| `QueryEnd` / `TrimFlush` | query_executor.c:28330-28335 → `memctx_thread_trim ()` :852-860 — pending 전부 :855-858, `memctx_account_flush ()` :608-621 |
| `NestBegin` / `NestEnd` | 중첩 `qexec_execute_query ()`(trim 없음 :28330) |
| `LateFree` | memory_context.h:354-362 `memctx_free ()`(`memctx_block_of (ptr)->kind == ROW` 면 무동작) → :1436-1446 `memctx_free_general ()`(GENERAL 아니면 무동작, 맞으면 `blk->owner` 의 free list 에 씀 :1447-1493) |
| `Acc`/`Spill` | `memctx_account ()` :590-605(델타가 ±1 MiB 에 닿으면 서버 합에 원자 덧셈) |

## 성질
MemCtxLifetime
- `NoUseAfterRelease` — 행보다 오래 사는 주인(바깥 행 값, 노드, attr cache)이 가진 값을 그 메모리가 rewind·delete 된 뒤 읽지 않는다(CTP 크래시 부류).
- `NoDeadContextUse` — 죽은(또는 다른 판의) 컨텍스트를 reset 하거나 창으로 켜지 않는다. `DeleteOnce` — 컨텍스트마다 delete 한 번, 낡은 판을 지우지 않는다.
- `NoOrphan` — 자식이 먼저(살아 있는 컨텍스트의 부모는 그것을 만든 그 판). `LiveCount` — live_contexts 와 실행 끝 assert. `AllDeletedAtEnd`.
- `CurrentSound` — `db_private_alloc ()` 은 죽은 것·ROW 아닌 것에서 받지 않는다. `CurrentRestored` — 창 안은 그 행 컨텍스트, 실행 안 창 밖은 NULL, 실행이 끝나면 들어올 때 값(모든 출구).
- `NoBadFree` — GENERAL 청크를 컨텍스트가 놓은 뒤 free 하지 않는다. `NoDeleteOfCurrent` — 현재 컨텍스트를 delete 하지 않는다(debug assert 자리).
- `NoHeapLeftAtEnd` / `NoPlanHeapLeft` — 값·plan 배열이 받은 private 힙 블록을 요청 끝 전에 주인이 놓는다(debug 의 restrack 이 요청 끝에 누수를 assert). `Ends`.

MemCtxBackend
- `OnePlace` — 쓴 슬롯은 모두 정확히 한 런, 정확히 한 자리(어느 스레드의 컨텍스트·kept·pending·반환 중·범위 자유 목록)에 있다: 두 컨텍스트가 한 블록을 갖지 않고, 범위로 돌아간 런을 캐시가 가리키지 않고, 이중 해제가 없다.
- `KindKept`·`KindNeverChanges`(행동 성질) — 런 종류 불변. `Headers` — 들고·kept·pending 인 런은 헤더가 그 종류, 범위의 런은 0.
- `Accounting` — 컨텍스트별·스레드별 mem_allocated = 들고 있는 런 합, cached/pending 바이트 = 목록 합, 서버 합 + 델타 = 스레드 합, |델타| < 1 MiB(묶음 여유).
- `CacheBound` — kept ≤ cap, pending ≤ 64 MiB. `IdleClean` — 질의 사이: 든 것·pending·반환 중 없음, 델타 0. `ServerExactWhenIdle` — 모두 쉬면 서버 합이 정확.
- `LateFreeSafe` — 늦은 해제는 ROW 헤더나 0 만 읽는다(다른 스레드 컨텍스트의 free list 를 건드리지 않음 = 1단계 격리). `AllFinish` — 모든 스레드가 끝난다(반환 경로 교착 없음).

## 결과
| 날짜 | 대상 | cfg | 판정 | 상태(생성/고유) | 깊이 | 시간 | 도구 |
|---|---|---|---|---|---|---|---|
| 2026-12-12 (.50) | before `59f29ae3b`(FIX_RULE·FIX_GUARD=FALSE), 바깥 2행×안쪽 2행, 중첩 1 | lifetime_before.cfg | **NoUseAfterRelease 위반**(기대대로) — 반례 12걸음, ops={컬렉션 TYPE_CONSTANT} | 61,593 / 46,417 | 12 | 3.0s | TLC2 2.19 (tla2tools v1.7.4, sha256 `936a2620…`) |
| 2026-12-12 (.50) | after `3ca889a4b`(둘 다 TRUE), 같은 범위 | lifetime_after.cfg | **전부 성립** — TypeOK·NoUseAfterRelease·NoDeadContextUse·DeleteOnce·NoOrphan·LiveCount·CurrentSound·CurrentRestored·NoBadFree·ModelSound·NoDeleteOfCurrent·AllDeletedAtEnd·NoHeapLeftAtEnd·Ends | 1,125,324 / 750,568 | 37 | 53.0s | 같음 |
| 2026-12-12 (.50) | 규칙만(가드 없음) | lifetime_rule_only.cfg | **NoUseAfterRelease 위반**(기대대로) — 12걸음, ops={DB_TYPE_NULL 도메인 TYPE_CONSTANT} | 41,940 / 31,897 | 12 | 2.9s | 같음 |
| 2026-12-12 (.50) | 가드만(규칙 없음) | lifetime_guard_only.cfg | 성립(NoUseAfterRelease·NoDeadContextUse·DeleteOnce·CurrentRestored) | 2,020,364 / 1,342,728 | 37 | 20.8s | 같음 |
| 2026-12-12 (.50) | after + C++ 예외(안쪽·중첩 창), 중첩 2회 같은 클론 | lifetime_exc.cfg | 성립(NoDeleteOfCurrent·누수 검사 제외 11개) | 6,328,607 / 4,198,971 | 44 | 73.3s | 같음 |
| 2026-12-12 (.50) | 같음 | lifetime_exc_debug.cfg | **NoDeleteOfCurrent 위반**(기대대로) — 9걸음 | 16,237 / 12,521 | 9 | 1.8s | 같음 |
| 2026-12-12 (.50) | 변이: is_current 가 주소만 비교(SERIAL_CHECK=FALSE), 예외 | lifetime_mut_noserial.cfg | **NoDeadContextUse 위반**(기대대로) — 19걸음 | 258,114 / 185,428 | 19 | 5.9s | 같음 |
| 2026-12-12 (.50) | after, plan 배열 1 MiB 초과 가능 | lifetime_plan_leak.cfg | **NoPlanHeapLeft 위반 — 발견 D2** — 10걸음 | 18,492 / 14,765 | 10 | 2.1s | 같음 |
| 2026-12-12 (.50) | 백엔드 `3ca889a4b`, 스레드 2·범위 4·런 1~2슬롯 두 종류·Cap 1·FlushHi 2(→1)·Batch 2·질의 1×런 3·중첩 1 | backend.cfg | **전부 성립** — OnePlace·KindKept·Headers·Accounting·CacheBound·IdleClean·ServerExactWhenIdle·KindNeverChanges | 17,719,683 / 4,865,430 | 32 | 171.3s(-workers 4) | TLC2 2.19 (tla2tools v1.7.4, sha256 `936a2620…`) |
| 2026-12-12 (.50) | 같은 범위 | backend_latefree.cfg | **LateFreeSafe 위반 — 발견 D1** — 반례 14걸음 | 6,771,364 / 1,617,612 | 15 | 34.0s | 같음 |
| 2026-12-12 (.50) | 스레드 **1**·질의 1×런 5·중첩 없음(늦은 해제는 자기 것뿐) | backend_latefree_self.cfg | **LateFreeSafe 위반 — D1 이 한 스레드로도** — 14걸음 | 34,462 / 14,437 | 14 | 6.5s(-workers 1) | 같음 |
| 2026-12-12 (.50) | 제안: ROW 런은 병합하지 않음(COALESCE_ROW=FALSE), 같은 범위 | backend_fix.cfg | **전부 성립**(LateFreeSafe 포함 8개 + KindNeverChanges) | 17,407,027 / 4,777,726 | 29 | 160.9s | 같음 |
| 2026-12-12 (.50) | 같은 범위 + 활성 | backend_live.cfg | **전부 성립** — 안전성 7개 + KindNeverChanges + AllFinish(반환·flush·trim 경로에서 멈추는 스레드 없음) | 17,719,683 / 4,865,430 | 32 | 488.7s(-workers 4) | 같음 |
| 2026-12-12 (.50) | 스레드 3·질의 1×런 2·중첩 없음 | backend_t3.cfg | **전부 성립** — 안전성 7개 + KindNeverChanges | 28,329,408 / 8,025,693 | 32 | 287.9s(-workers 4) | 같음 |
| 2026-12-12 (.50) | 백엔드, MaxRun 1(2슬롯 런은 놓자마자 반환 — bypass 를 올린 설정) | backend_longrun.cfg | **전부 성립** — 안전성 7개 + KindNeverChanges + AllFinish | 23,808,755 / 6,281,408 | 37 | 749.8s | 같음 |
| 2026-12-12 (.50) | 질의 2회(×런 3 또는 2) 범위 — 안전성·활성 | (지운 cfg) | 끝내지 못함 — 1,500s 시간 초과(활성 포함), 안전성만도 상태 큐가 3 GB 를 넘어 중단. 질의를 넘는 재사용은 안 봄(아래 「모델이 보지 않는 것」) | — | — | — | 같음 |

## 반례 ↔ 코드
### before 반례(lifetime_before, 12걸음) — CTP `bug_bts_7769` debug 코어와 같은 꼴
`ExecBegin`(query_executor.c:28315-28318) → `OuterOpen`(scan_memctx_start) → `PlanBuild` → `OuterNext`: 바깥 행의 컬렉션 컬럼이 val_list 에 디스크 이미지째
(object_primitive.c:7287 copy=false → :6909) → `InnerOpen`: 59f29ae3b 는 TYPE_CONSTANT 의 도메인을 보지 않아(query_evaluator.c:3430-3437) 적격 → 스캔·행 컨텍스트
(scan_manager.c:747·:752) → `InnerEnter`: reset + 전환(:3640-3648) → `InnerEval`: `eval_some_eval` :723 → `set_tform_disk_set`(59f29ae3b, 가드 없음)
→ `or_get_set` 의 `col_expand_array`·`new_block` 이 **행 컨텍스트**에서 할당 — 이미지는 바깥 값이 쥔다 → `InnerExit` → `InnerNext` → `InnerEnter`: 다음 안쪽 행의
`memctx_reset` 이 그 메모리를 되감음 → `InnerEval`: 바깥 값의 원소를 읽음 = 해제 뒤 사용(코어의 `eval_element_as_held` :240 ← `eval_some_eval` :735).
after 는 두 장치 모두에서 막힌다: 규칙이 이 필터를 부적격으로(행 컨텍스트 없음), 가드가 언팩을 private 힙으로.

### 규칙만으로는 모자라고 가드만으로 충분하다(lifetime_rule_only / guard_only)
규칙만(가드 없음)이면 **DB_TYPE_NULL 도메인 TYPE_CONSTANT**(평평한 타입으로 셈 — :3322-3326)가 적격으로 남아 같은 12걸음 반례가 난다. 감사 문서 §5.2-1 이 이 경우를
가드에 맡긴다고 쓴 그대로이고, 가드만(규칙 없음)이면 모델 범위에서 성립 — 가드가 이 부류를 닫는 장치, 규칙은 문서화된 1차 방어선이다(성능 면에서는 규칙이 필터를
통째로 빼므로 바깥 컬렉션 필터는 행 컨텍스트 이득을 잃는다).

### 예외 경로(lifetime_exc 성립 · lifetime_exc_debug 위반 9걸음)
안쪽 창에서 C++ 예외 → :3657-3660 의 복귀를 건너뛰어 current = 행 컨텍스트로 남음 → 실행 scope_exit 의 `memctx_delete (&exec_ctx)` 가 자식인 행 컨텍스트를 지울 때
current 를 NULL 로(memory_context.c:1173-1181), 그 뒤 query·current 복원 → **release 는 모든 성질 성립**(CurrentRestored·DeleteOnce·AllDeletedAtEnd).
debug 는 같은 자리에서 `memctx_check_failed ("deleting the current context")` → assert. 중첩 실행이 예외로 끝난 뒤 같은 클론의 다음 중첩 실행은 같은 스택 주소의
실행 컨텍스트를 갖는데, `scan_memctx_is_current ()` 의 serial 비교(scan_manager.c:696)가 죽은 스캔/행 컨텍스트를 잊게 한다 — 주소만 비교하는 변이는 19걸음 만에
죽은 행 컨텍스트를 reset 한다(lifetime_mut_noserial). 코드 판단: 실행기 위에 catch 가 없고 서버 `new` 는 NULL 을 돌려주므로(memory_wrapper.hpp, query_opfunc.c:8107)
평가에서 예외가 빠져나가는 경로는 찾지 못했다 — 결함 아님, 안전장치가 모델 범위에서 맞다는 확인.

### D1 — ROW 런 병합이 "늦은 해제는 언제나 무동작" 계약을 깬다(backend_latefree, 14걸음) — 모델이 찾음, 코드 읽기로 경로 확인, 실행 재현은 안 함
최단 반례(backend_latefree, 스레드 2): t1 이 ROW 1슬롯 런 0·1·2 를 받아(`memctx_global_get` 새 슬롯 :551-557) 놓음 — 0 은 kept, 1·2 는 pending(:813-823) → 바깥 실행 끝 trim(:852-858)이
1·2 를 범위로(MADV_DONTNEED :653-662 → ROW 목록 push :664-670) → t2 가 2슬롯 ROW 런을 요청(`memctx_row_alloc ()` 의 64 KiB 초과 행 값 :1293-1312) — 새 슬롯이
모자라(:551) `memctx_coalesce (ROW)`(:464-512)가 [1]·[2] 를 [1..2] 로 합치고 다시 찾아(:558-562) 내줌, 헤더는 슬롯 1 에만(:765-773) → 옛 런 2 의 값을
(어느 스레드든 — 최단 반례는 t2) 늦게 free: `memctx_free ()`(memory_context.h:354-362)가 `memctx_block_of (ptr)` = 슬롯 2 의 시작 — 이제 t2 값의 **사용자 데이터** — 를 헤더로 읽는다.
그 바이트가 1(GENERAL)로 읽히면 `memctx_free_general ()` :1443-1493 이 사용자 데이터를 `owner` 로 따라가 free list 에 쓴다(다른 스레드의 메모리를 망가뜨림).
- 한 스레드로도 난다(backend_latefree_self, 14걸음): t1 이 ROW 1슬롯 런 넷으로 범위를 다 쓰고(:551-557) 놓으면 0 은 kept, 1·2·3 은 pending — 런 3 을 놓을 때 pending 이 flush 표(코드 64 MiB)를
  넘어 오래된 1·2 가 범위로(:824-827 → :686-715 → return_runs) → **같은 질의**의 2슬롯 ROW 요청이 병합된 [1..2] 를 받고 → 자기 옛 값(런 2)을 늦게 free.
  코드로는 질의 하나가 64 MiB 넘게 행 블록을 놓은 뒤, 범위가 소진된 상태에서 64 KiB 넘는 행 값을 받고, 그 전에 만든 행 값을 `qexec_clear_xasl ()` 등에서 clear 하는 순서다.
- 계약: memory_context.h:37-39("always finds a ROW header and does nothing"), `memctx_global_put ()` 주석 :575-578, 그리고 expr_compile.c:8765-8767 이 "cached by now or
  serve another context" 인 블록을 가정한다. 병합만이 옛 시작 슬롯을 다른 런의 **안쪽**으로 만든다(분할·캐시 재사용은 그러지 않음 — 모델의 다른 cfg 가 확인).
- 도달 조건: 병합은 범위의 새 슬롯이 다 쓰였을 때만(`memctx_reserve_size` 기본 64 GB, 최소 64 MB) + 그 ROW 런이 늦은 해제 전에 범위로 돌아가야 함(질의 중
  pending 64 MiB 초과 flush, 또는 trim 뒤에 남은 값) + 합친 런을 64 KiB 초과 ROW 값이 받아야 함. 기본값에서는 매우 드물다고 본다(추정).
- 제안(모델로 확인): `memctx_coalesce ()` 를 GENERAL 에만 — backend_fix.cfg(COALESCE_ROW=FALSE)에서 LateFreeSafe 포함 전부 성립. 비용: ROW 런 단편화 시 새 슬롯을 더 씀.

### D2 — 1 MiB 를 넘는 page batch plan 배열이 놓이지 않는다(lifetime_plan_leak, 10걸음) — 모델이 찾음, 코드 읽기로 경로 확인, 크기 도달은 확인 안 함
`expr_batch_plan_build ()` 가 plan 컨텍스트를 만들면(expr_batch.c:4238-4250) 배열은 `eb_plan_alloc ()` 으로 받는데 1 MiB 초과는 private 힙(:915·:926), 그리고
`eb_grow ()` 의 `db_private_realloc` :947 이 컨텍스트 배열을 1 MiB 넘게 키우면 private 힙으로 옮긴다(memory_alloc.c:620-630). 그런데 `expr_batch_plan_free ()` 의
컨텍스트 갈래(:4383-4402)는 `reprs[].cols/keys` 만 `memctx_owns_ptr` 로 걸러 놓고 `memctx_delete (ctx)` 로 끝낸다 — `vecs`·`vsrc`·`lsrc`·`cols`·`steps`·`leaves`·`kid_leaf`·
`aggs`·`keys`·`shared`·`proj`·`hbuild_keys`·`hbuild_cols` 가 private 힙이면 남는다(컨텍스트 없는 갈래 :4403-4421 은 모두 놓는다). release 는 요청 끝
`db_clear_private_heap ()` 이 거두지만, debug 는 `db_private_alloc` 이 restrack 에 올린 것이라 요청 끝 `pop_resource_tracks ()`(network_sr.c:1030)의 누수 검사가 assert.
배열 수 상한(`EB_MAX_*`)은 reprs 밖에 없어 항이 수만 개인 필터·투영이면 닿을 수 있다고 본다(추정, 실행 확인 안 함). 제안: 컨텍스트 갈래에서도 위 배열마다
`!memctx_owns_ptr ()` 면 `db_private_free_and_init`(reprs 와 같은 꼴, 컨텍스트를 지우기 **전에**).

## 코드 대조(§3-T) — 하지 않음, 모델 안에서만
대응표(위)는 3ca889a4b 를 `git show` 로 읽어 쓴 사람의 주장이다. trace 대조(계측 패치 + unitseam 실행)는 하지 않았다: 이번 작업 조건이
엔진 리포 읽기 전용이고, CTP 와 예약된 A/B 벤치가 CUBRID 환경을 쓰는 중이라 빌드 트리 플래그로 TU 를 컴파일하는 unitseam 도 돌리지 않았다.
따라서 after 성립은 **모델 안에서만** 근거다. 다음에 할 것(조건이 풀리면): `MemCtxBackend` 행동마다 `TLA_TRACE_BEGIN/END`(block_get·block_put·return_runs 의
madvise/push·thread_trim)를 넣은 patch 와 두 스레드 Catch2 시나리오(기존 `unit/base/memory_context.api` 의 hooks 재사용), 그리고 반례 D1 의 단위 재현
(작은 `memctx_reserve_size` 로 범위를 소진 → ROW 1슬롯 런 둘을 범위로 반환 → 2슬롯 ROW 요청 → 옛 시작 슬롯의 `memctx_block_of ()->kind` 가 사용자 데이터).

## 모델이 보지 않는 것
- 값의 "지연 실체화"는 컬렉션의 디스크 이미지 언팩 하나만 둔다(감사 §5.3 의 전수 결론을 가정으로 받음). 다른 연산자 내부의 숨은 영속 캐시(감사 §4-1)는 없다.
- 적격 판정의 나머지 규칙(산술 결과·변환 도메인·상태 있는 연산자·깊이 32·RLIKE·TYPE_FUNC·서브쿼리)은 피연산자 종류에 넣지 않았다 — 59f29ae3b 와 3ca889a4b 가 같다.
- GENERAL 청크 단위 free list·크기 등급·`memctx_realloc_ptr ()` 의 제자리 확장, reset 콜백(1단계 코드에 등록하는 곳 없음), keeper 블록, self-hosted/embedded 저장.
- 병렬 워커(컨텍스트를 만들지 않음 — `ts->query == NULL`), 다른 스레드가 plan 에 표현을 더하는 경로(`eb_plan_alloc ()` 의 `ts` 비교로 private 힙 — 읽기로만 확인).
- 런 할당기의 `mprotect` 커밋 실패, `realloc` 실패로 잃는 자유 런, `MEMCTX_RETURN_BATCH`(256) 경계, `memctx_thread_final ()`, debug 빌드의 0x7f 덮기(release 의미만).
- 헤더 바이트의 C11 데이터 경합(늦은 해제의 읽기와 다른 스레드의 헤더 쓰기 — 같은 종류 값이라 x86 에서 무해)은 한 걸음 원자로 본다.
- 백엔드에서 한 스레드가 **질의를 넘어** kept 런을 다시 쓰는 경우(질의 2회 범위는 시간 안에 끝내지 못함). trim 뒤 상태(IdleClean·ServerExactWhenIdle·CacheBound)는 질의 1회 판이 매번 확인한다.
- 같은 클론을 두 요청이 다시 쓰는 경우(예외 뒤 `keep->plan` 재사용)는 바깥 실행을 한 번만 돌려 보지 않는다(예외가 실행기를 빠져나가면 서버가 끝나므로).
