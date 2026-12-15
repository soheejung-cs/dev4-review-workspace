# memctx_budget — 질의 수명 메모리 컨텍스트 2단계의 작업 메모리(그랜트·예약·예산)

- 이슈: CBRD-28848 2단계(엔진 브랜치 `CBRD-28848`, PR 전 로컬). **after = `2be5fa08f`**(2단계 커밋 736baf274..2be5fa08f; 후속 c277b9236 은 GROUP BY 예산 읽기 한 곳·memoize 키 없는 안쪽 — 이 모델의 행동은 그대로).
  before 는 develop 판이 아니다(2단계는 새 기능 — 예약이 없다): **결함 변이 둘**을 상수로 켠다. 2026-12-12 (.50), 사용자(메인 세션) 요청.
- 대상(2be5fa08f): `memory_context.c` `memctx_grant_compute/acquire/shrink/reserve/release`·`memctx_grant_live_budget`·`memctx_reserve`·
  `memctx_account_flush`·`memctx_thread_trim`·`memctx_budget_begin/end`, `qexec_execute_query ()` 의 예산·debug 확인, 연산자 시작·성장·clear —
  `hjoin_build_start/end/clear` (query_hash_join.c), `qexec_alloc/free_agg_hash_context`·`qexec_hash_gby_agg_tuple` (query_executor.c),
  `check_hash_list_scan`·`scan_open_list_scan`·`scan_free_hash_list_scan` (scan_manager.c), `new_memoize_storage`·`clear_memoize_storage`·
  `memoize_put` (memoize.cpp), `sq_cache_initialize`·`sq_put`·`sq_cache_destroy` (subquery_cache.c), `xasl_merge_stats` (xasl_iteration.cpp).
- **2026-12-15 갱신 (PR#9229 리뷰 r4924474625 대응, 엔진 `ab1291e0b` — `54cf293bd` 다음 커밋)**: 그랜트를 **받는 순간 서버 합계에 올린다**.
  그랜트가 서버 합계에 쥐는 몫은 `memctx_grant_charge ()` = `max (bytes - in_context, reserved)` — 상한(컨텍스트에 든 몫은 블록 집계가 세므로 뺀다) 또는
  컨텍스트 밖 실사용이 그보다 크면 그것. `Start` 는 스레드 델타를 먼저 반영하고(`memctx_account_flush`) 카운터를 읽어 그랜트를 정한 뒤 같은 걸음에 더한다
  (`ATOMIC_CAS_64` 한 번 — 사이에 카운터가 바뀌면 다시 정한다). `Grow`·`Shrink`(새 행동, `memctx_grant_shrink`)·`Cover`(새 행동,
  `memctx_grant_in_context`)는 몫의 변화분만 스레드 합·델타로, 해제는 몫 전체를 되돌린다. 상수 `RESERVE_AT_ACQUIRE = FALSE` 가 PR head `09b45889b`
  (그랜트는 카운터에 아무것도 올리지 않음)다. 새 성질 `AdmitBound`: 살아 있는 그랜트 합 ≤ L + 지연(Batch−1)×(스레드−1) − 1 + 상한 하나 + 하한×(나머지 수).
- 실행(dev4 루트, 측정 코어를 피해 `taskset -c 24-27`; 유한 모델의 끝 상태는 교착이 아니므로 `--no-deadlock`):
  ```
  python3 tools/tla/tlc_run.py tla/base/memctx_budget/MemCtxBudget.tla --config tla/base/memctx_budget/after.cfg      --expect ok        --no-deadlock --workers 4
  python3 tools/tla/tlc_run.py tla/base/memctx_budget/MemCtxBudget.tla --config tla/base/memctx_budget/after_q.cfg    --expect ok        --no-deadlock --workers 4
  python3 tools/tla/tlc_run.py tla/base/memctx_budget/MemCtxBudget.tla --config tla/base/memctx_budget/before.cfg     --expect violation --no-deadlock
  python3 tools/tla/tlc_run.py tla/base/memctx_budget/MemCtxBudget.tla --config tla/base/memctx_budget/before_sum.cfg --expect violation --no-deadlock
  python3 tools/tla/tlc_run.py tla/base/memctx_budget/MemCtxBudget.tla --config tla/base/memctx_budget/cross.cfg      --expect violation --no-deadlock
  python3 tools/tla/tlc_run.py tla/base/memctx_budget/MemCtxBudget.tla --config tla/base/memctx_budget/cross_sum.cfg  --expect ok        --no-deadlock --workers 4
  python3 tools/tla/tlc_run.py tla/base/memctx_budget/MemCtxBudget.tla --config tla/base/memctx_budget/after_aptr_small.cfg  --expect ok        --no-deadlock --workers 4
  python3 tools/tla/tlc_run.py tla/base/memctx_budget/MemCtxBudget.tla --config tla/base/memctx_budget/before_aptr.cfg       --expect violation --no-deadlock
  python3 tools/tla/tlc_run.py tla/base/memctx_budget/MemCtxBudget.tla --config tla/base/memctx_budget/before_aptr_exact.cfg --expect violation --no-deadlock
  python3 tools/tla/tlc_run.py tla/base/memctx_budget/MemCtxBudget.tla --config tla/base/memctx_budget/after_admit.cfg       --expect ok        --no-deadlock --workers 4
  python3 tools/tla/tlc_run.py tla/base/memctx_budget/MemCtxBudget.tla --config tla/base/memctx_budget/before_admit.cfg      --expect violation --no-deadlock
  python3 tools/tla/tlc_run.py tla/base/memctx_budget/MemCtxBudget.tla --config tla/base/memctx_budget/after_cover.cfg       --expect ok        --no-deadlock --workers 4
  python3 tools/tla/tlc_run.py tla/base/memctx_budget/MemCtxBudget.tla --config tla/base/memctx_budget/after_workers_q.cfg   --expect ok        --no-deadlock --workers 4
  python3 tools/tla/tlc_run.py tla/base/memctx_budget/MemCtxBudget.tla --config tla/base/memctx_budget/before_workers_q.cfg  --expect violation --no-deadlock
  ```

## 무엇을 모델로 했나
스레드 둘. t1 은 실행(`qexec_execute_query ()` — 실행마다 예산 하나, serial = epoch)을 돌며 연산자 a1(상한 8)·a2(상한 4)를 쓰고, t2 는 실행에서 b1 을
쓰거나 실행 밖에서 병렬 워커처럼 w2 를 쓴다(예산 없음 — 서버 안전망만). 연산자는 시작할 때 그랜트를 받고(`memctx_grant_acquire`), 자라며 예약을
맞추고(`memctx_grant_reserve`, ResVals), 출구(정상·오류·인터럽트) 하나에서 clear 된다(`memctx_grant_release`). 예약은 스레드의 정확한 합과 델타를 움직이고,
델타는 Batch 를 넘을 때나 trim(바깥 실행 끝·병합 워커 라운드 끝) 때 공유 카운터로 간다. 그랜트는 공유 카운터만 읽는다(relaxed — 델타는 늦다).
그랜트 식은 `memctx_grant_compute ()` 그대로(정수 나눗셈, L = 8 이라 S > 4 부터 줄고 S ≥ 8 이면 하한 2).

| 모델 행동 | 코드 (2be5fa08f) |
|---|---|
| `Begin(t)` | query_executor.c `qexec_execute_query ()` — `memctx_budget_begin (memctx_ts, &work_budget, memctx_query_work_mem_size)` (memory_context.c `memctx_budget_begin`: parent = ts->account, serial = ++serial_counter, granted 0) |
| `Start(t, o)` | `memctx_grant_acquire ()` — S = `memctx_Server_in_use.value + memctx_Server_reserved.value`(plain 로드), L = `memctx_server_work_mem_limit ()`, 예산 = ts->account(워커는 NULL), `memctx_grant_compute ()`, granted += g. 호출: `hjoin_build_start`·`qexec_alloc_agg_hash_context`·`check_hash_list_scan`·`new_memoize_storage`·`sq_cache_initialize` |
| `Grow(t, o, n)` | `memctx_grant_reserve ()` → `memctx_reserve ()`(reserved·delta_reserved += d, \|delta\| ≥ MEMCTX_ACCOUNT_BATCH 면 `ATOMIC_INC_64 (&memctx_Server_reserved)`). 호출: `hjoin_build_start`(추정)·`hjoin_build_end`(실사용/M)·`qexec_hash_gby_agg_tuple`(hash_size)·`scan_open_list_scan`(ostk 표)·`memoize_put`·`sq_put`·`sq_cache_initialize` |
| `Exit(t, o, k)` | `memctx_grant_release ()` — reserved 를 0 으로(현재 스레드), 살아 있는 예산(주소+serial, `memctx_grant_live_budget`)이면 granted 차감, memset 0; 쥔 것 없으면 무동작(두 번째 clear 는 제자리 걸음). 호출: `hjoin_build_clear`·`qexec_free_agg_hash_context`·`scan_free_hash_list_scan`·`clear_memoize_storage`·`sq_cache_destroy` — 그리고 `qexec_clear_xasl ()` 가 이것들을 모든 출구에서 부른다 |
| `End(t)` | `qexec_execute_query ()` scope_exit: `memctx_budget_end`(debug granted 0) → 바깥 실행이면 `assert (memctx_ts->reserved == before)` → `memctx_thread_trim` → `memctx_account_flush`(delta_reserved 를 카운터로). 그 앞의 `qexec_clear_xasl ()` 가 모든 연산자를 clear 하므로 End 는 그 스레드의 연산자가 모두 놓였을 때만 |
| `Trim(t)` | `qexec_gby_px_worker ()` 라운드 끝 `memctx_thread_trim`(실행 밖 풀 스레드) |
| `CrossClear(t, o)` (CROSS_RELEASE) | 2be5fa08f 이전 `xasl_merge_stats ()` — 병렬 스캔 워커가 trace 를 합치며 `clear_memoize_storage (nullptr, dst_node)` 로 리더 저장소를 지움. 2be5fa08f 는 `trace_dropped` 표시로 바꿔 리더의 clear 만 놓는다 |
| `JobClear(j2)` / `MainClear(j2)` (APTR_JOBS) | 병렬 aptr job: t2(px_query_task 워커)가 t1 실행의 블록을 돌며 memoize 저장소를 만듦(`new_memoize_storage` — 그랜트·예약이 워커에) → 워커의 `qexec_clear_xasl_for_parallel_aptr ()` 는 저장소를 지우지 않고 메인에 넘김(trace 수치) → t1 의 `qexec_clear_xasl ()` → `clear_memoize_storage ()`. APTR_RELEASE_ON_WORKER = TRUE 는 bb0cd0369 의 `release_memoize_grant ()`(워커 clear 에서 그랜트만 놓음), FALSE 는 c277b9236 |
| `Exit` + LEAK_ON_ERROR | 결함 변이: 오류 출구가 release 없이 연산자 상태만 버림(예: `hjoin_build_start` 의 실패 반환 3곳이 `delete bs` 전에 release 를 안 했다면) |

## 성질
- `I1_Sum`(계약 I1) — 공유 카운터 + 모든 스레드 델타 = 살아 있는 그랜트가 쥔 몫(`memctx_grant_charge`)의 합. 매 걸음. (12-15 전: 예약 합)
- `AdmitBound`(12-15, 리뷰 r4924474625) — 함께 시작한 연산자가 모두 상한을 받지 못한다: 살아 있는 그랜트 합 ≤ L + (Batch−1)×(스레드 수−1) − 1 + 상한 최대 + 하한×(쥔 수−1).
- `I2_ReleasedOnce` — 받은 그랜트는 정확히 한 번 놓인다(두 번 없음, 연산자가 사라질 때 빠짐 없음).
- `I3_GrantBounds`(계약 I2) — 그랜트는 [min(하한, 상한), 상한].
- `BudgetExact` — 실행 중 예산의 granted = 그 실행(serial)의 살아 있는 그랜트 합. `BudgetClean` — 실행이 끝나면 granted 0(`memctx_budget_end` debug 확인).
- `ExactAtRest` — 실행이 끝나고 그 스레드 연산자가 없으면 정확한 예약 합 0(`qexec_execute_query` 바깥 끝 debug assert).
- `OwnerReleases` — 그랜트는 받은 스레드에서만 놓인다(bb0cd0369 의 debug 검사 `memctx_grant_release`: owner 불일치). 
- `QueryCap` — Q > 0 이면 granted ≤ Q + 하한 × 연산자 수. `DeltaBound` — 델타는 Batch 안. `NoDriftAtRest` — 연산자·델타가 없으면 카운터 0(표류 없음).

## 결과 (2026-12-12, TLC 2.19 / tla2tools 1.7.4, 워커 4)
| cfg | 기대 | 결과 |
|---|---|---|
| after | 성립 | 성립 — 상태 11,096,622 · 고유 819,959 · 깊이 33 · 35.1s |
| after_q (Q = 6) | 성립 | 성립 — 상태 6,327,626 · 고유 489,907 · 깊이 32 · 21.1s |
| before (LEAK_ON_ERROR) | 위반 | 위반 `I2_ReleasedOnce` — 반례 4상태: Begin → a2 Start(g = 4) → a2 Exit "error"(release 없이 버림) |
| before_sum (LEAK_ON_ERROR, I1 만) | 위반 | 위반 `I1_Sum` — 반례 4상태: t2(워커) w2 Start → Grow(예약 1, 델타 1) → Exit "error"(release 없이 버림): 델타 1 이 남는데 살아 있는 예약은 0 — 이후 모든 그랜트가 읽는 표류 |
| cross (CROSS_RELEASE) | 위반 | 위반 `BudgetExact` — 반례 4상태: t1 Begin → a1 Start → t2 CrossClear(a1): t1 의 예산은 t2 의 사슬에 없어 granted 가 남는다 |
| cross_sum (CROSS_RELEASE, 카운터 성질만, 실행 1·시작 1) | 성립 | 성립 — 상태 901,640 · 고유 93,214 · 깊이 22 · 5.8s (실행 2·시작 2 는 20분 안에 끝나지 않아 범위를 줄임) — 다른 스레드의 해제도 공유 카운터 합(I1)·한 번 해제(I2)는 지킨다; 깨지는 것은 주인 스레드의 예산·정확한 합(cross) |

| after_aptr (APTR_JOBS, 수정, 시작 2) | 성립 | 시간 초과(1200s, 상태 저장소 0.9GB) — 범위를 줄인 after_aptr_small 로 판정 |
| after_aptr_small (같은 것, 시작 1) | 성립 | 성립 — 상태 9,248,070 · 고유 614,130 · 깊이 29 · 81.2s |
| before_aptr (APTR_JOBS, c277b9236) | 위반 | 위반 `OwnerReleases` — 반례 5상태: t1 Begin → t2 j2 Start(워커, 예산 없음) → JobClear(워커가 그랜트를 쥔 채 넘김) → MainClear(t1 이 놓음) = CTP 코어의 경로 |
| before_aptr_exact (같은 것, ExactAtRest 만) | 위반 | 위반 `ExactAtRest` — 6상태: … → MainClear → t1 End 에서 t1 의 정확한 합이 −예약(코어: −816, 워커 +816) |

(12-12 2회차 — 위 표의 after·after_q·before·before_sum·cross·cross_sum 은 APTR 변수를 더한 판으로 다시 돌려 같은 판정: after 819,959 · after_q 489,907 · before I2(3상태) · before_sum I1 · cross BudgetExact · cross_sum 119,626)

## 결과 (2026-12-15, 받는 순간 예약 — 엔진 ab1291e0b, TLC 2.19 / tla2tools 1.7.4, 워커 4, taskset 24-27)
after·after_q 는 `ShrinkVals = {2}` 와 `AdmitBound` 를 더한 판, 나머지 옛 cfg 는 `RESERVE_AT_ACQUIRE = TRUE`·`ShrinkVals = {}`·`CovVals = {}` 만 더해 다시 돌렸다.

| cfg | 기대 | 결과 |
|---|---|---|
| after (Shrink, AdmitBound 포함) | 성립 | 성립 — 상태 6,030,871 · 고유 421,181 · 깊이 27 · 36.4s |
| after_q (Q = 6) | 성립 | 성립 — 상태 5,144,787 · 고유 364,803 · 깊이 27 · 37.7s |
| after_admit (L = 4 — 상한 하나가 L/2 의 두 배) | 성립 | 성립 — 상태 2,632,083 · 고유 200,473 · 깊이 27 · 22.9s |
| before_admit (`RESERVE_AT_ACQUIRE = FALSE` = PR head 09b45889b, AdmitBound 만) | 위반 | 위반 `AdmitBound` — 반례 4상태: t1 Begin → a1 Start(server 0 → 8) → t2 w2 Start(server 여전히 0 → 8): 합 16 > 한계 14. 아무도 예약하기 전에 시작한 둘이 모두 상한을 받는다 |
| after_cover (`CovVals = {2, 8}`, 실행 1·시작 1) | 성립 | 성립 — 상태 12,067,651 · 고유 599,366 · 깊이 23 · 65.7s |
| before (LEAK_ON_ERROR) | 위반 | 위반 `I1_Sum` — 3상태(이제 그랜트 자체가 카운터에 있어, 놓지 않고 버리면 예약이 0 이어도 합이 깨진다 — 전에는 I2 가 먼저) |
| before_sum | 위반 | 위반 `I1_Sum` — 3상태 |
| cross (CROSS_RELEASE) | 위반 | 위반 `BudgetExact` — 4상태 |
| cross_sum | 성립 | 성립 — 상태 206,941 · 고유 21,745 · 깊이 17 · 5.5s |
| after_aptr_small | 성립 | 성립 — 상태 1,719,424 · 고유 125,689 · 깊이 24 · 16.8s |
| before_aptr | 위반 | 위반 `OwnerReleases` — 5상태 |
| before_aptr_exact | 위반 | 위반 `ExactAtRest` — 5상태 |

읽는 법: 받는 순간 예약은 **놓지 않고 버린 그랜트의 값을 키운다** — 전에는 예약(대개 작다)만 표류했지만 이제 상한 전체가 S 에 남는다(before·before_sum 이
3상태로 짧아진 이유). 모든 출구의 release(I2)가 더 중요해졌다 — debug 빌드의 `memctx_budget_end`·`ts->reserved` 검사가 잡는 범위는 그대로다.
모델이 줄인 것: `Start` 의 델타 반영과 CAS 를 한 걸음으로 보았다(코드는 반영 → 읽기 → CAS 재시도; 다른 스레드가 끼면 다시 읽으므로 성공한 CAS 시점의
한 걸음과 같다). 블록 집계(`in_use`·`cached`)는 여전히 모델 밖이다 — S 의 그 두 항은 relaxed 로드 그대로다.

## 결과 (2026-12-15 2회차, 병렬 워커가 질의 예산에 — 엔진 87208a933, 리뷰 본문 표 12·자기 리뷰 G11-03)
상수 `WORKERS_IN_Q` 를 더했다(옛 cfg 는 모두 `FALSE` — 행동이 같다: after 6,030,871 · after_q 5,144,787 · after_aptr_small 1,719,424 · after_cover 12,067,651 ·
after_admit 2,632,083 상태로 전과 같은 수, before·cross·before_aptr 는 같은 위반). `TRUE` 면 job 연산자 j2(t2 = px_query_task 워커)가 t1 실행의 예산에서 받는다
— 엔진의 `memctx_budget_join ()`(`worker_manager::push_task ()` 가 감싼 `budget_task` 가 작업 시작에 부르고 끝에 `memctx_budget_leave ()`).
`Start` 는 예산 잔여로 그랜트를 정하고 같은 걸음에 `granted["t1"]` 에 더한다(코드: `budget->granted` CAS → 서버 카운터 CAS, 뒤가 실패하면 예산에서 도로 뺌),
해제·shrink 는 워커에서 `LiveBud` 로 t1 의 예산을 찾아 뺀다. 새 성질 `QueryCapWithWorkers`: Q > 0 이고 t1 이 실행 중이면 a1·a2·j2 의 그랜트 합 ≤ Q + 하한 × 3.

| cfg | 기대 | 결과 |
|---|---|---|
| after_workers_q (`APTR_JOBS`·`WORKERS_IN_Q` = TRUE, Q = 6, Shrink) | 성립 | 성립 — 상태 3,538,636 · 고유 233,063 · 깊이 23 · 31.9s (BudgetExact·BudgetClean·OwnerReleases·ExactAtRest·I1 포함) |
| before_workers_q (`WORKERS_IN_Q` = FALSE = 3d92c1613 이전, `QueryCapWithWorkers` 만) | 위반 | 위반 — 반례 5상태: t1 Begin → a2 Start(4) → t2 j2 Start(예산 없음: 상한 8) → a1 Start(잔여 2): 합 14 > 6 + 2×3 |

모델이 전제로 둔 것(코드 대조로 확인): (1) `End(t1)` 은 job 연산자가 놓인 뒤에만 — `worker_manager::release_workers ()` 가 작업을 기다리고, 예산은 그 뒤
`qexec_execute_query ()` 의 scope_exit 에서 끝난다. (2) 워커가 받은 그랜트는 그 작업 안에서 워커가 놓는다 — px_scan_task `finalize ()` 의 clone clear,
`qexec_clear_xasl_for_parallel_aptr ()`(memoize 는 `release_memoize_grant ()`). 모델이 보지 않는 것: 예산 CAS 를 읽기·더하기 두 걸음으로 쪼갠 변이(단위 B12 의
변이 `mut_budget_no_cas` 도 창이 좁아 못 잡았다 — 성질은 "Start 가 한 걸음" 이라는 모델의 전제로만 선다), 워커 스레드에서 시작한 중첩 실행의 예산
(부모의 잔여를 워커마다 따로 읽는다 — 완화로 남김).

## 왜 처음 판은 CTP 코어의 경로를 못 봤나
처음 판(7b2f174)은 연산자마다 주인 스레드를 정해 두고 `Exit` 를 주인만 하게 했고, `End(t)` 의 선행 조건을 "그 스레드가 시작한 연산자가 모두 놓였다" 로
두었다 — 곧 "연산자는 시작한 스레드가 clear 한다" 를 **전제**로 넣었다. 이 전제는 코드에서 확인한 것이 아니라 계획(Q4-a: 워커는 자기 클론·블록을 정리)에서
가져왔고, 다른 스레드의 clear 는 `xasl_merge_stats` 한 곳(`CROSS_RELEASE`, before 로만)으로 다뤘다. 그런데 `qexec_clear_xasl_for_parallel_aptr ()` 는 memoize
저장소를 의도적으로(trace 수치) 메인에 남긴다 — 코드의 clear 경로 지도(어느 clear 가 어느 연산자를 지우나)가 모델 밖에 있었다. 성질(I1 합·한 번 해제)은
맞았지만, 모델이 허용한 행동이 코드가 할 수 있는 행동보다 좁았다. 고친 판은 job 연산자의 넘김(JobClear·MainClear)을 행동으로 넣고, 주인 아닌 해제를
`OwnerReleases` 로 직접 잡는다. 남은 한계: 다른 clear 경로가 또 연산자를 넘기는지는 여전히 코드 대조로 본다 — 이번에 소비자 다섯의 clear 를
`qexec_clear_xasl`·`qexec_clear_xasl_for_parallel_aptr`·워커 클론 clear(px_scan_task finalize, hjoin 2단계 워커) 세 갈래와 대조해 memoize 만 넘겨짐을 확인했다.

## 모델이 보지 않는 것
- 블록 집계(`memctx_Server_in_use`): 1단계 `MemCtxBackend` 가 본다. 여기서 S 는 예약 카운터뿐 — 그랜트 식의 입력 범위(S ≤ L/2, L/2 < S < L, S ≥ L)는 ResVals 합으로 모두 닿는다(3+3+1 > 4, ≥ 8 은 두 스레드 합).
- 해시 조인 워커·병렬 GROUP BY 병합 워커: 계정을 만지지 않으므로(Q4-a) 행동이 없다. 병합 표는 컨텍스트 메모리라 블록 집계 쪽.
- 큰 청크(`memctx_alloc_large`)의 수명: 단위 suite `unit/base/memory_context.budget` L1~L4 와 `unit/base/memory_hash.hls_ctx`.
- 그랜트 식의 실수 산술: 정수로 근사 — 정확한 경계는 단위 G1~G6(무작위 20만 건 포함).
- 코드 대조(tla.md §3-T trace)는 하지 않았다 — 서버 빌드·실행이 막힌 동안이라 "모델 안에서만".
