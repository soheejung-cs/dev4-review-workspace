# memctx_request — 요청 컨텍스트의 구간·세대·주인 검사·retire (CBRD-28848 3단계)

- 이슈: CBRD-28848 3단계(엔진 worktree `~/dev/scratch/wt28848p3`, 브랜치 `CBRD-28848-p3`, base `bb0cd0369`). 2026-12-12 (.50), 메인 세션 요청.
- 명세 `MemCtxRequest.tla` — 스레드 엔트리 하나의 요청 컨텍스트(주인 Owner)와, 그 포인터를 언제든·어느 스레드에서든 놓을 수 있는 코드.
  주소는 요청 컨텍스트의 첫 블록(keeper, reset 이 남김) 안의 깎는 자리 NAddrs 개. 청크 머리에 깎을 때의 세대.
- 스위치(before/after): `CheckEpoch`(세대 검사), `CheckOwner`(주인 스레드 검사), `DepthCounted`(구간을 깊이로 — FALSE 면 db_on_server 를 따라
  SA 메서드 호출의 안쪽 exit 가 최외곽처럼 보인다), `ReleaseOnRetire`(retire 가 요청 컨텍스트·캐시 반환).
- 실행(dev4 루트, 측정 코어를 피해):
  ```
  taskset -c 28-31 python3 tools/tla/tlc_run.py tla/base/memctx_request/MemCtxRequest.tla --config tla/base/memctx_request/after.cfg --expect ok --no-deadlock
  ```
  유한 모델(MaxEpoch·MaxHeld)이라 끝 상태가 있어 `--no-deadlock`.

## 결과 (2026-12-12)
| cfg | 스위치 | 불변식 | 판정 |
|---|---|---|---|
| after | 모두 켬 | NoForeignCorruption · NoLateCorruptionUnlessRecarved · OuterSafe · RetireEmpty | 성립(상태 34,873, 고유 6,960, 깊이 25) |
| before_foreign | CheckEpoch·CheckOwner 끔 | NoForeignCorruption | 위반 4상태: 할당 → 다른 스레드가 해제(받아들여짐) |
| before_late | CheckEpoch 끔 | NoLateCorruptionUnlessRecarved | 위반 5상태: 할당 → 요청 끝(reset) → 다음 요청이 그 주소를 아직 안 깎음 → 늦은 해제가 빈칸 목록에 넣음 |
| before_nest | DepthCounted 끔 | OuterSafe | 위반 4상태: 바깥 begin → 안쪽 begin → 안쪽 end 가 reset(바깥 요청 메모리 소멸) |
| before_retire | ReleaseOnRetire 끔 | RetireEmpty | 위반 4상태: 요청 → retire 뒤 캐시·요청 컨텍스트가 엔트리에 남음 |
| after_limit | 모두 켬 | NoCorruption | **위반 7상태 = 설계 한계**: 늦은 포인터의 주소가 새 세대에 다시 깎이면 머리가 새 세대라 해제가 받아들여져 새 청크를 놓는다(lea 의 늦은 해제와 같은 손상). 단위 `memory_context.request` Q3b 가 같은 꼴을 실코드로 보인다 |

## 모델 ↔ 코드 (CBRD-28848-p3 HEAD)
| 모델 | 코드 |
|---|---|
| `Begin` | memory_context.c `memctx_request_begin ()` — depth ++, 바깥이면 요청 컨텍스트(없으면 `memctx_create (NULL, "request", GENERAL)` + TRACKED·REQUEST)를 base·current 로. 백엔드가 켜져 있을 때만 |
| `End` / `Reset` | `memctx_request_end ()` — depth --, 0 이면 current·base NULL 뒤 `memctx_reset ()` → `memctx_reset_slow ()`(자식·콜백·큰 청크·keeper 외 블록 → 캐시, 빈칸 목록 비움, `ctx->epoch = ++serial_counter`) + `memctx_thread_trim ()`. 호출: network_sr.c `net_server_request` end 레이블의 `db_clear_private_heap ()`, network_interface_cl.c `exit_server_no_thread_entry ()`, px_worker_manager_global.cpp `worker_entry_manager::on_recycle/on_retire` |
| `AllocCarve` / `AllocFree` | memory_alloc.c `db_private_alloc ()` → memory_context.h `memctx_alloc ()` 인라인(범프면 머리 `{cls, 0, ctx->epoch}` 한 번에, 빈칸 목록 pop 은 같은 세대) / memory_context.c `memctx_general_alloc ()` |
| `Free` 의 검사 | memory_context.h `memctx_free_checked ()`(release 인라인: `ctx->ts == ts && chunk->epoch == ctx->epoch`) / memory_context.c `memctx_free_checked_slow ()`(owner NULL·남의 스레드·옛 세대 → `memctx_refused ()` 카운터, debug 는 `memctx_check_failed`) / memory_alloc.c `db_private_free_from_context ()`(ts = thrd 또는 TLS) |
| `Retire` | thread_entry_task.cpp `entry_manager::retire_context ()` → `memctx_thread_release ()`(요청 컨텍스트 `memctx_delete_tree`, kept·pending 런 일괄 반환) |
| `Claim` | 엔트리 풀의 다음 claim — 엔트리 매니저 잠금이 happens-before |
| `DepthCounted = FALSE` | 바꾸기 전에 생각할 수 있던 꼴: 구간을 `db_on_server` 0→1/1→0 으로 셈 — query_method.cpp `EXIT_SERVER_IN_METHOD_CALL` 가 실행 중에 0 으로 만든다 |

모델이 다루지 않는 것: 블록이 스레드 캐시·범위로 돌아가 다른 컨텍스트에 붙은 뒤의 늦은 해제(주인 검사가 거름 — 같은 스레드의 다른 컨텍스트면 세대로), 큰 청크, ROW(해제 무동작).
