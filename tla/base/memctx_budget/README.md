# memctx_budget — 질의 수명 메모리 컨텍스트 2단계의 작업 메모리(그랜트·예약·예산)

- 이슈: CBRD-28848 2단계(엔진 브랜치 `CBRD-28848`, PR 전 로컬). **after = `2be5fa08f`**(2단계 커밋 736baf274..2be5fa08f; 후속 c277b9236 은 GROUP BY 예산 읽기 한 곳·memoize 키 없는 안쪽 — 이 모델의 행동은 그대로).
  before 는 develop 판이 아니다(2단계는 새 기능 — 예약이 없다): **결함 변이 둘**을 상수로 켠다. 2026-12-12 (.50), 사용자(메인 세션) 요청.
- 대상(2be5fa08f): `memory_context.c` `memctx_grant_compute/acquire/shrink/reserve/release`·`memctx_grant_live_budget`·`memctx_reserve`·
  `memctx_account_flush`·`memctx_thread_trim`·`memctx_budget_begin/end`, `qexec_execute_query ()` 의 예산·debug 확인, 연산자 시작·성장·clear —
  `hjoin_build_start/end/clear` (query_hash_join.c), `qexec_alloc/free_agg_hash_context`·`qexec_hash_gby_agg_tuple` (query_executor.c),
  `check_hash_list_scan`·`scan_open_list_scan`·`scan_free_hash_list_scan` (scan_manager.c), `new_memoize_storage`·`clear_memoize_storage`·
  `memoize_put` (memoize.cpp), `sq_cache_initialize`·`sq_put`·`sq_cache_destroy` (subquery_cache.c), `xasl_merge_stats` (xasl_iteration.cpp).
- 실행(dev4 루트, 측정 코어를 피해 `taskset -c 24-27`; 유한 모델의 끝 상태는 교착이 아니므로 `--no-deadlock`):
  ```
  python3 tools/tla/tlc_run.py tla/base/memctx_budget/MemCtxBudget.tla --config tla/base/memctx_budget/after.cfg      --expect ok        --no-deadlock --workers 4
  python3 tools/tla/tlc_run.py tla/base/memctx_budget/MemCtxBudget.tla --config tla/base/memctx_budget/after_q.cfg    --expect ok        --no-deadlock --workers 4
  python3 tools/tla/tlc_run.py tla/base/memctx_budget/MemCtxBudget.tla --config tla/base/memctx_budget/before.cfg     --expect violation --no-deadlock
  python3 tools/tla/tlc_run.py tla/base/memctx_budget/MemCtxBudget.tla --config tla/base/memctx_budget/before_sum.cfg --expect violation --no-deadlock
  python3 tools/tla/tlc_run.py tla/base/memctx_budget/MemCtxBudget.tla --config tla/base/memctx_budget/cross.cfg      --expect violation --no-deadlock
  python3 tools/tla/tlc_run.py tla/base/memctx_budget/MemCtxBudget.tla --config tla/base/memctx_budget/cross_sum.cfg  --expect ok        --no-deadlock --workers 4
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
| `Exit` + LEAK_ON_ERROR | 결함 변이: 오류 출구가 release 없이 연산자 상태만 버림(예: `hjoin_build_start` 의 실패 반환 3곳이 `delete bs` 전에 release 를 안 했다면) |

## 성질
- `I1_Sum`(계약 I1) — 공유 카운터 + 모든 스레드 델타 = 살아 있는 그랜트의 예약 합. 매 걸음.
- `I2_ReleasedOnce` — 받은 그랜트는 정확히 한 번 놓인다(두 번 없음, 연산자가 사라질 때 빠짐 없음).
- `I3_GrantBounds`(계약 I2) — 그랜트는 [min(하한, 상한), 상한].
- `BudgetExact` — 실행 중 예산의 granted = 그 실행(serial)의 살아 있는 그랜트 합. `BudgetClean` — 실행이 끝나면 granted 0(`memctx_budget_end` debug 확인).
- `ExactAtRest` — 실행이 끝나고 그 스레드 연산자가 없으면 정확한 예약 합 0(`qexec_execute_query` 바깥 끝 debug assert).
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

## 모델이 보지 않는 것
- 블록 집계(`memctx_Server_in_use`): 1단계 `MemCtxBackend` 가 본다. 여기서 S 는 예약 카운터뿐 — 그랜트 식의 입력 범위(S ≤ L/2, L/2 < S < L, S ≥ L)는 ResVals 합으로 모두 닿는다(3+3+1 > 4, ≥ 8 은 두 스레드 합).
- 해시 조인 워커·병렬 GROUP BY 병합 워커: 계정을 만지지 않으므로(Q4-a) 행동이 없다. 병합 표는 컨텍스트 메모리라 블록 집계 쪽.
- 큰 청크(`memctx_alloc_large`)의 수명: 단위 suite `unit/base/memory_context.budget` L1~L4 와 `unit/base/memory_hash.hls_ctx`.
- 그랜트 식의 실수 산술: 정수로 근사 — 정확한 경계는 단위 G1~G6(무작위 20만 건 포함).
- 코드 대조(tla.md §3-T trace)는 하지 않았다 — 서버 빌드·실행이 막힌 동안이라 "모델 안에서만".
