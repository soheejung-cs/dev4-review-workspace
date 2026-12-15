# memctx_purge — 반환 데몬은 "한 주기 내내 쓰이지 않은 양" 만 돌려주는가

- 이슈: CBRD-28848, PR #9229 재설계 2단계(리뷰어 본문 표 4항 — 질의 스레드의 `madvise`·반환 정책). 2026-12-16 (.50).
- 대상: 엔진 로컬 브랜치 `CBRD-28848-pool` — `a51186ead`(반환 데몬·저수위 규칙). 기점 `aef53005c`.
- 대상 함수(`src/base/memory_context.c`): `memctx_pool_resident_sub ()`(저수위 갱신) · `memctx_buddy_take ()` · `memctx_pool_get_dedicated ()` · `memctx_pool_purge_period ()`(주기 끝) · `memctx_pool_purge ()`(반환, exact).

## 무엇을 모델로 했나
풀의 "상주하는 빈 메모리" 를 1쪽·2쪽 블록 몇 개(`free1`·`free2`)로 두고, 코드의 워드 `low`(그 주기 중 최저값)와 별개로 **유령 변수 `gmin`** 이 진짜 최저값을 따라간다. 스레드는 언제든 블록을 받고(`Take*` — 상주 블록 먼저) 놓는다(`Put*`). 데몬은 주기 끝(`PeriodEnd`)에 `surplus = low` 를 읽고 다음 주기를 시작한 뒤, 락을 놓았다 잡으며 블록을 하나씩 반환한다(`Give*`) — 그 사이에도 스레드가 받고 놓는다.

| 모델 행동 | 코드 |
|---|---|
| `Take1`·`Take2` | `memctx_pool_get ()` → `memctx_buddy_take ()` → `memctx_pool_resident_sub ()` — 카운터를 줄이는 자리에서 `low` 갱신 |
| `Put1`·`Put2` | `memctx_pool_put ()` → `memctx_buddy_free (kept)` — 카운터만 늘고 `low` 는 그대로 |
| `PeriodEnd` | `memctx_pool_purge_period ()` — 한 임계구역에서 `surplus = resident_low`, `resident_low = resident_pages` |
| `Give1`·`Give2` | `memctx_pool_purge (surplus, exact)` — 남은 양에 들어가는 블록만(`EXACT`), 반환도 카운터를 줄이므로 새 주기의 `low` 가 내려감 |

## 성질
- **`OnlyUnused`** — 주기 끝에 반환하려는 양(`surplus`)은 그 주기 내내 비어 있던 양(`gmin`)을 넘지 않고, 실제로 반환한 양은 `surplus` 를 넘지 않는다.
- `LowIsMin` — 코드의 워드가 진짜 최저값과 같다(따라서 현재 상주량보다 크지 않다).
- `NeverMore` — 한 번의 반환이 정한 양을 넘지 않는다.

## 결과 (tla2tools v1.7.4, workers 4, `N1 = N2 = 3`)
| cfg | 상수 | 기대 | 결과 | 뜻 |
|---|---|---|---|---|
| `after.cfg` | `TRACK`·`RESET_FIRST`·`EXACT` 모두 TRUE | 성립 | 169,428 상태 / 고유 37,642 / 깊이 46 | 코드 그대로: 네 성질 성립 — 스레드가 반환 도중에 받고 놓아도 |
| `before_no_track.cfg` | `TRACK = FALSE` | 위반 | `OnlyUnused`("surplus above what stayed free"), 7걸음 | 변이: 받는 자리에서 저수위를 안 고치면 주기 중에 쓰였다 돌아온 메모리를 반환한다 |
| `before_reset_after.cfg` | `RESET_FIRST = FALSE` | 위반 | `OnlyUnused`(같은 사유), 6걸음 | 변이: 다음 주기의 시작값을 반환이 끝난 뒤에 잡으면 반환 중에 스레드가 가져간 것을 잊는다 |
| `before_overshoot.cfg` | `EXACT = FALSE` | 위반 | `OnlyUnused`("gave back more than the surplus"), 9걸음 | 변이: 마지막 블록을 통째로 주면 정한 양을 넘는다(`memctx_pool_trim ()` 의 방식 — SA 전용) |

위반 config 는 판정뿐 아니라 **위반한 성질과 `bad` 의 사유**가 의도한 것인지 trace 로 확인했다.

## 모델이 보지 않는 것
- **어느 블록인가.** 규칙은 양(量)이다 — 주기 내내 비어 있던 "그 블록" 이 아니라 그만큼의 블록을 주소 높은 세그먼트부터 준다. 블록의 정체는 보지 않는다.
- 스레드 캐시(스레드당 1 MiB 까지는 풀에 오지 않는다), 전용 세그먼트(같은 규칙 — 단위 `buddy` B15), 세그먼트 은퇴(`../memctx_buddy/`), 깨우기 간격(1초 하한 — 단위 `buddy` B16).
- 코드 대조(trace validation)는 하지 않았다. 같은 경로를 실제 코드로 지나는 단위: `unit/base/memory_context.buddy` B15(오르내리는 풀 반환 0 · 잉여만 · 블록이 잉여보다 크면 남김) · B11(스레드 4 + trim 스레드 + 주기 스레드).

## 실행
```
cd ~/dev/docs/dev4-review-workspace
python3 tools/tla/tlc_run.py tla/base/memctx_purge/MemCtxPurge.tla --config tla/base/memctx_purge/after.cfg --expect ok --workers 4 --no-deadlock
for c in before_no_track before_reset_after before_overshoot; do python3 tools/tla/tlc_run.py tla/base/memctx_purge/MemCtxPurge.tla --config tla/base/memctx_purge/$c.cfg --expect violation --workers 4 --no-deadlock; done
```
