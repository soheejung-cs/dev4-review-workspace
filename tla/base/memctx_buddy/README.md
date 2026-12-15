# memctx_buddy — 세그먼트·버디 백엔드에서 free 가 무엇을 읽고 나서 움직이는가

- 이슈: CBRD-28848, PR #9229 재설계(리뷰어 본문 표 1·2·4·5·14항, 인라인 r4924474575·r4924474585·r4924474677). 2026-12-15 (.50).
- 대상: 엔진 로컬 브랜치 `CBRD-28848-be` — `5e334bb84`(백엔드 코어) · `8933f977c`(컨텍스트를 새 백엔드로). 기점 `a75094291`.
- 대상 함수(`src/base/memory_context.c` "segments" 절, `memory_context.h`): `memctx_segment_new_buddy ()`·`memctx_segment_unpublish ()`·`memctx_unit_retire ()`·`memctx_pool_get ()`/`memctx_buddy_take ()`·`memctx_pool_put ()`/`memctx_buddy_free ()`·`memctx_pool_trim ()`·`memctx_attach_block ()`·`memctx_block_put ()`·`memctx_free_routed ()`·`memctx_free_routed_slow ()`·`memctx_ptr_context ()`.
- 형제 명세 `../memctx_free/` 는 옛 백엔드(슬롯 표)의 free 판정이다. 이 명세가 새 백엔드에서 그 자리를 잇는다.

## 무엇을 모델로 했나
유닛(세그먼트 1 MiB 의 블록 밖 메타데이터) 하나, 그 유닛이 서술할 수 있는 세그먼트 주소 둘(`Segs = {1, 2}` — 세그먼트가 사라진 뒤 **같은 유닛이 다른 주소에 재사용**되는 것을 보려고), 페이지 4개(차수 0~2 의 버디), 스레드 둘.
스레드는 블록을 받아(`Get`) 컨텍스트에 붙이고(`Attach`) 떼고(`Detach` — 스레드 캐시) 풀에 놓는다(`Put` — 짝과 병합). 풀은 세그먼트를 만들고(`GrowInit`→`GrowBase`→`GrowPublish`) 없앤다(`Unpublish`→`ClearPages`→`ClearBase`→`Unmap`).
**어느 스레드든 언제든 아무 주소나** free 할 수 있다(`FreeStart` — 늦은 free·남의 블록·사라진 세그먼트의 주소 포함). free 는 걸음마다 한 워드만 읽고(`FreePage`: 페이지 바이트, `FreeHead`: 머리의 첫 워드), 마지막(`FreeRead`)에만 세그먼트 안의 메모리(청크 헤더·컨텍스트)를 읽는다.

| 모델 행동 | 코드 |
|---|---|
| `GrowInit`·`GrowBase`·`GrowPublish` | `memctx_segment_new_buddy ()` — 유닛의 페이지 바이트 → `unit->base` → 페이지 맵 항목(release 저장) |
| `Get` | `memctx_pool_get ()` → `memctx_buddy_take ()` — 풀 락 아래 한 구간: 쪼개기, 페이지 바이트 HEAD/INNER, 머리 owner NULL |
| `Attach` | `memctx_attach_block ()` — `head->ctx`, 마지막에 `head->owner` |
| `Detach` | `memctx_block_put ()` — 스레드의 "마지막 블록" 을 잊고(`FORGET`), `head->owner = NULL` 먼저 |
| `Put` | `memctx_pool_put ()` → `memctx_buddy_free ()` — 풀 락 아래 한 구간: 페이지 바이트 FREE, 짝과 병합 |
| `Unpublish`·`ClearPages`·`ClearBase`·`Unmap` | `memctx_segment_unpublish ()`(페이지 맵 항목 지움) → `memctx_unit_retire ()`(페이지 바이트 NONE → base 0) → 락 밖 `munmap` |
| `FreeStart` | `memctx_free_routed ()` — 스레드가 마지막으로 free 한 블록 안이면 곧바로 `FreeRead`, 아니면 `memctx_unit_of ()`(페이지 맵) |
| `FreePage` | `memctx_unit_page ()` + `MEMCTX_PAGE_IS_HELD_GENERAL ()` |
| `FreeHead` | `memctx_unit_head ()` + `MEMCTX_ATOMIC_LOAD (&head->owner) == ts` |
| `FreeRead` | `head->ctx`·`chunk->epoch`·`ctx->epoch` 읽기, 그리고 `ts->free_base/free_size/free_ctx` 갱신 |

## 성질
- `Tiling`·`NoFreeBuddies` — 블록들이 유닛을 빈틈없이 덮고 각자 크기에 정렬, 같은 차수의 빈 짝이 동시에 없다(놓을 때 병합).
- `OwnerHolds` — 머리가 스레드를 이름하면 그 스레드의 컨텍스트가 그 블록을 쥐고 있다.
- `UnmapOnlyFree` — 세그먼트는 쥔 블록이 없을 때만 내려간다.
- `LastIsHeld` — 스레드가 기억하는 "마지막 블록" 은 그 스레드의 컨텍스트가 쥔 블록이다.
- **`NoBadRead`** — free 가 세그먼트 안의 메모리를 읽는 것은, 그 주소가 **읽는 스레드의 컨텍스트가 쥔 블록 안**이고 그 세그먼트가 매핑돼 있고 따라간 머리가 그 블록의 머리일 때뿐이다.

## 결과 (tla2tools v1.7.4, `taskset -c 24-27`, workers 4)
| cfg | 상수 | 기대 | 결과 | 뜻 |
|---|---|---|---|---|
| `after.cfg` | `FORGET = TRUE`, `IN_BLOCK = FALSE` | 성립 | 92,110,562 상태 / 고유 7,319,048 / 깊이 38 / 266초 | 코드 그대로: 일곱 성질 모두 성립 — 세그먼트 제거·유닛 재사용과 free 가 어떻게 엇갈려도 free 는 남의 블록·내려간 세그먼트를 읽지 않는다 |
| `before_forget.cfg` | `FORGET = FALSE` | 위반 | `NoBadRead` 위반, 13걸음 | 변이: 블록을 놓을 때 "마지막 블록" 을 잊지 않으면, 그 블록이 풀로 가 다른 스레드에 잡힌 뒤의 free 가 남의 메모리를 읽는다 — `memctx_block_put ()` 의 `ts->free_size = 0` 이 필요한 이유 |
| `before_inblock.cfg` | `IN_BLOCK = TRUE` | 위반 | `NoBadRead` 위반, 6걸음 | 옛 구조(블록 헤더가 블록 안): 주소가 우리 것임을 안 뒤 블록을 읽으면, 남이 쥔 블록(리뷰어 r4924474575)이나 값의 바이트(r4924474585)를 읽는다 |

(첫 판은 스레드가 "마지막 유닛" 을 기억하는 지름길이었고, `unit->base` 대조를 빼면 12걸음에 위반했다 — 유닛이 다른 주소에 재사용된 뒤의 free. 그 지름길은 스레드 혼자 아는 "마지막 블록" 으로 바꿨다: 공유 워드를 읽지 않고, 무효화가 그 스레드의 `memctx_block_put ()` 한 자리다.)

## 왜 성립하나 (코드 주석 "why a late free is safe" 와 같은 논증)
스레드 T 가 주소 p 를 free 하다가 머리의 첫 워드에서 **자기 자신**을 읽었다면, T 는 지금 그 머리의 블록을 쥐고 있고 free 가 시작되기 전부터 쥐고 있었다(그 워드에 T 를 쓰는 것은 T 뿐이고, T 는 지금 free 중이다). 그러면 그 블록의 세그먼트는 그동안 내내 매핑돼 있었고 유닛은 같은 1 MiB 를 서술했으므로, 페이지 맵으로 닿은 유닛은 p 의 유닛이고 읽은 페이지 바이트는 T 의 블록이 잡힐 때 쓰인 값이다. 자기 자신이 아니면 더 읽지 않는다.

## 모델이 보지 않는 것
- **청크 헤더의 내용.** `FreeRead` 뒤의 세대(epoch) 비교는 모델 밖이다. 같은 주소가 같은 세대에 다시 깎인 경우의 늦은 free 는 구별하지 못한다(memory_context.h 계약에 적힌 한계) — 큰 청크 블록의 안쪽 주소는 머리의 표시(`MEMCTX_HEAD_LARGE`)로 청크 헤더를 읽기 전에 걸러진다(단위 `memory_context.row_coalesce` C3, `api` T21).
- **ROW 세그먼트.** 페이지 바이트가 ROW 면 아무것도 읽지 않는다 — 걸음이 없다. ROW 세그먼트는 내려가지 않는다(코드 규칙, 단위 `buddy` B3·B7).
- **전용 세그먼트**(1 MiB 초과), **페이지의 상주/반환 상태**(FREE·MIXED·RETURNED — 순수 집계·선호 순서, 단위 `buddy` B1·B2 의 불변조건 검사기가 본다), **스레드 캐시 상한·서버 카운터**(단위 `buddy` B8·B12).
- **munmap 된 주소의 `db_private_free ()`.** 페이지 맵이 "우리 것 아님" 이라 답하면 private 힙으로 넘어간다 — 계약이 금하는 늦은 free(GENERAL)만 그 길에 닿는다. 모델은 "백엔드가 읽지 않는다" 까지만 본다.
- 풀 락 아래의 여러 저장을 한 걸음으로 뒀다(`Get`·`Put`). 락 없는 독자에게 보이는 순서가 의미를 갖는 세그먼트 발행·제거, 붙이기·떼기만 걸음을 나눴다.

## 가정
- 머리의 첫 워드가 빈 블록의 리스트 링크(다른 머리의 주소)일 때 그것이 어떤 스레드 상태의 주소와도 같지 않다(다른 매핑의 다른 객체) — 모델은 "스레드 아님" 으로 둔다.
- 코드 대조(trace validation)는 하지 않았다 — 모델 안에서만. 같은 경로를 실제 코드로 지나는 단위: `unit/base/memory_context.buddy` B7(늦은 free 5종을 PROT_NONE 아래에서)·B11(스레드 4 + 늦은 free 스레드 + trim 스레드)·B13(마지막 블록).

## 실행
```
cd ~/dev/docs/dev4-review-workspace
taskset -c 24-27 python3 tools/tla/tlc_run.py tla/base/memctx_buddy/MemCtxBuddy.tla --config tla/base/memctx_buddy/after.cfg --expect ok --workers 4 --timeout 1500
taskset -c 24-27 python3 tools/tla/tlc_run.py tla/base/memctx_buddy/MemCtxBuddy.tla --config tla/base/memctx_buddy/before_forget.cfg --expect violation --workers 4
taskset -c 24-27 python3 tools/tla/tlc_run.py tla/base/memctx_buddy/MemCtxBuddy.tla --config tla/base/memctx_buddy/before_inblock.cfg --expect violation --workers 4
```
