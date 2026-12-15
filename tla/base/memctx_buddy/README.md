# memctx_buddy — 세그먼트·버디 백엔드에서 free 가 무엇을 읽고 나서 움직이는가

- 이슈: CBRD-28848, PR #9229 재설계(리뷰어 본문 표 1·2·4·5·14항, 인라인 r4924474575·r4924474585·r4924474677). 2026-12-15 (.50).
- 대상: 엔진 로컬 브랜치 `CBRD-28848-be` — `5e334bb84`(백엔드 코어) · `8933f977c`(컨텍스트를 새 백엔드로). 기점 `a75094291`.
- 대상 함수(`src/base/memory_context.c` "segments" 절, `memory_context.h`): `memctx_segment_new_buddy ()`·`memctx_segment_unpublish ()`·`memctx_unit_retire ()`·`memctx_pool_get ()`/`memctx_buddy_take ()`·`memctx_pool_put ()`/`memctx_buddy_free ()`·`memctx_pool_trim ()`·`memctx_attach_block ()`·`memctx_block_put ()`·`memctx_free_routed ()`·`memctx_free_routed_slow ()`·`memctx_ptr_context ()`.
- 형제 명세 `../memctx_free/` 는 옛 백엔드(슬롯 표)의 free 판정이다. 이 명세가 새 백엔드에서 그 자리를 잇는다.
- **2026-12-16 갱신(2단계, 브랜치 `CBRD-28848-pool` `2a26dfa52`):** 세그먼트 제거가 `munmap` 에서 **은퇴(주소 유지)** 로 바뀌었다 — `memctx_segment_retire_begin ()`·`memctx_os_retire ()`·`memctx_segment_retire_end ()`·`memctx_segment_revive ()`. 명세에 은퇴·재사용 행동과 성질 둘(`HeldIsMapped`·`NoLea`)을 더했고, 옛 제거 경로는 상수 `RETIRE = FALSE`(1단계 판)와 `CAP = TRUE`(상한을 넘은 전용 세그먼트)로 남겼다. `../memctx_purge/` 는 반환 데몬의 저수위 규칙이다.

## 무엇을 모델로 했나
유닛(세그먼트 1 MiB 의 블록 밖 메타데이터) 하나, 그 유닛이 서술할 수 있는 세그먼트 주소 둘(`Segs = {1, 2}` — 세그먼트가 사라진 뒤 **같은 유닛이 다른 주소에 재사용**되는 것을 보려고), 페이지 4개(차수 0~2 의 버디), 스레드 둘.
스레드는 블록을 받아(`Get`) 컨텍스트에 붙이고(`Attach`) 떼고(`Detach` — 스레드 캐시) 풀에 놓는다(`Put` — 짝과 병합). 풀은 세그먼트를 만들고(`GrowInit`→`GrowBase`→`GrowPublish`), 쥔 블록이 없으면 **은퇴**시키고(`RetireBegin` — 락 아래 페이지 전부 DEAD → `RetireMap` — 락 밖에서 메모리 반납 → `RetireEnd`) 같은 주소에 다시 매핑한다(`ReviveMap`→`ReviveOpen`). 유닛은 그동안 페이지 맵에 남는다. 주소를 아주 내놓는 길(`Unpublish`→`ClearPages`→`ClearBase`→`Unmap`)은 은퇴한 세그먼트에서만(`CAP`), 또는 은퇴가 없던 1단계 판에서(`RETIRE = FALSE`) 열린다.
**어느 스레드든 언제든 아무 주소나** free 할 수 있다(`FreeStart` — 늦은 free·남의 블록·사라진 세그먼트의 주소 포함). free 는 걸음마다 한 워드만 읽고(`FreePage`: 페이지 바이트, `FreeHead`: 머리의 첫 워드), 마지막(`FreeRead`)에만 세그먼트 안의 메모리(청크 헤더·컨텍스트)를 읽는다.

| 모델 행동 | 코드 |
|---|---|
| `GrowInit`·`GrowBase`·`GrowPublish` | `memctx_segment_new_buddy ()` — 유닛의 페이지 바이트 → `unit->base` → 페이지 맵 항목(release 저장) |
| `Get` | `memctx_pool_get ()` → `memctx_buddy_take ()` — 풀 락 아래 한 구간: 쪼개기, 페이지 바이트 HEAD/INNER, 머리 owner NULL |
| `Attach` | `memctx_attach_block ()` — `head->ctx`, 마지막에 `head->owner` |
| `Detach` | `memctx_head_put ()`(`memctx_block_put ()`·큰 청크 반환이 모두 거친다) — 스레드의 "마지막 블록" 을 잊고(`FORGET`), `head->owner = NULL` 먼저 |
| `Put` | `memctx_pool_put ()` → `memctx_buddy_free ()` — 풀 락 아래 한 구간: 페이지 바이트 FREE, 짝과 병합 |
| `RetireBegin` | `memctx_pool_purge ()` → `memctx_segment_retire_begin ()` — 락 아래: 빈 블록을 리스트에서 떼고 페이지 바이트 전부 `MEMCTX_PAGE_DEAD`, 어느 리스트에도 없음(`pend`) |
| `RetireMap` | `memctx_os_retire ()` — 락 밖: `mmap (PROT_NONE, MAP_FIXED | MAP_NORESERVE)` 로 덮음(`mem = FALSE`) |
| `RetireEnd` | `memctx_segment_retire_end ()` — 이제야 은퇴 리스트에(재사용 가능) |
| `ReviveMap`·`ReviveOpen` | `memctx_segment_revive ()`/`memctx_os_revive ()`(`mprotect` RW) → `memctx_unit_free_whole ()` + 빈 리스트 |
| `Unpublish`·`ClearPages`·`ClearBase`·`Unmap` | `memctx_segment_unpublish ()`(페이지 맵 항목 지움) → `memctx_unit_release ()`(페이지 바이트 NONE → base 0) → 락 밖 `munmap` — 상한(`MEMCTX_RETIRED_DEDICATED_MAX`)을 넘은 은퇴 전용 세그먼트만 |
| `FreeStart` | `memctx_free_routed ()` — 스레드가 마지막으로 free 한 블록 안이면 곧바로 `FreeRead`, 아니면 `memctx_unit_of ()`(페이지 맵) |
| `FreePage` | `memctx_unit_page ()` + `MEMCTX_PAGE_IS_HELD_GENERAL ()` |
| `FreeHead` | `memctx_unit_head ()` + `MEMCTX_ATOMIC_LOAD (&head->owner) == ts` |
| `FreeRead` | `head->ctx`·`chunk->epoch`·`ctx->epoch` 읽기, 그리고 `ts->free_base/free_size/free_ctx` 갱신 |

## 성질
- `Tiling`·`NoFreeBuddies` — 블록들이 유닛을 빈틈없이 덮고 각자 크기에 정렬, 같은 차수의 빈 짝이 동시에 없다(놓을 때 병합).
- `OwnerHolds` — 머리가 스레드를 이름하면 그 스레드의 컨텍스트가 그 블록을 쥐고 있다.
- `UnmapOnlyFree` — 세그먼트는 쥔 블록이 없을 때만 은퇴하거나 내려간다.
- **`HeldIsMapped`** — 누가 쥔 블록의 메모리는 있다(은퇴의 매핑이 쥔 블록을 덮지 않는다).
- **`NoLea`** — 한 번이라도 내준 주소의 free 가 "우리 것 아님" 으로 판정되는 일이 없다(그러면 `db_private_free ()` 가 private 힙에 넘긴다).
- `LastIsHeld` — 스레드가 기억하는 "마지막 블록" 은 그 스레드의 컨텍스트가 쥔 블록이다.
- **`NoBadRead`** — free 가 세그먼트 안의 메모리를 읽는 것은, 그 주소가 **읽는 스레드의 컨텍스트가 쥔 블록 안**이고 그 세그먼트가 매핑돼 있고 따라간 머리가 그 블록의 머리일 때뿐이다.

## 결과 (tla2tools v1.7.4, `taskset -c 24-27`, workers 4) — 2026-12-16, 은퇴 판
| cfg | 상수 | 기대 | 결과 | 뜻 |
|---|---|---|---|---|
| `after.cfg` | `RETIRE = TRUE`, `CAP = FALSE`, `FORGET = TRUE` | 성립 | 84,242,914 상태 / 고유 6,437,384 / 깊이 33 / 204초 | 코드 그대로(버디 세그먼트·ROW 세그먼트): 아홉 성질 모두 성립 — 은퇴·재매핑과 free 가 어떻게 엇갈려도 free 는 남의 블록·메모리 없는 주소를 읽지 않고, 내준 주소의 free 가 private 힙으로 가지 않는다 |
| `after_cap.cfg` | `CAP = TRUE`, 불변식에서 `NoLea` 제외 | 성립 | 350,917,506 상태 / 고유 28,403,104 / 깊이 56 / 677초 | 상한을 넘은 전용 세그먼트(주소를 아주 내놓고 유닛을 다른 주소에 재사용)까지 넣어도 `NoBadRead`·`HeldIsMapped` 등 여덟 성질 성립 |
| `limit_cap.cfg` | `CAP = TRUE`, `NoLea` 포함 | 위반 | `NoLea` 위반, 11걸음 | **알려진 한계**: 상한을 넘겨 `munmap` 된 주소의 늦은 free 는 private 힙으로 간다(코드 주석 relaxation) |
| `before_unmap.cfg` | `RETIRE = FALSE` | 위반 | `NoLea` 위반, 8걸음 | 1단계 판(빈 세그먼트를 `munmap`): 늦은 free 가 private 힙으로 — 은퇴가 닫는 후퇴 |
| `before_early_revive.cfg` | `EARLY_REVIVE = TRUE` | 위반 | `HeldIsMapped` 위반, 8걸음 | 변이: 메모리를 내리는 매핑이 아직 가는 중인 세그먼트를 다시 매핑하면, 그 매핑이 누가 쥔 블록을 덮는다 — 은퇴 중인 세그먼트를 어느 리스트에도 두지 않는 이유(`MEMCTX_SEGMENT_RETIRING`) |
| `before_forget.cfg` | `FORGET = FALSE` | 위반 | `NoBadRead` 위반, 13걸음 | 변이: 블록을 놓을 때 "마지막 블록" 을 잊지 않으면, 그 블록이 풀로 가 다른 스레드에 잡힌 뒤의 free 가 남의 메모리를 읽는다 |
| `before_inblock.cfg` | `IN_BLOCK = TRUE` | 위반 | `NoBadRead` 위반, 6걸음 | 옛 구조(블록 헤더가 블록 안): 주소가 우리 것임을 안 뒤 블록을 읽으면, 남이 쥔 블록(리뷰어 r4924474575)이나 값의 바이트(r4924474585)를 읽는다 |

위반 config 는 판정뿐 아니라 **위반한 성질 이름**이 의도한 것인지 확인한다(이 판의 첫 실행에서 `Tiling` 정의가 은퇴 상태를 몰라 모든 변이가 `Tiling` 으로 걸렸다 — 판정 도구는 "위반" 만 본다).

1단계 판(2026-12-15, 은퇴 없음, 일곱 성질): `after.cfg` 92,110,562 상태 / 고유 7,319,048 / 깊이 38 / 266초.

(첫 판은 스레드가 "마지막 유닛" 을 기억하는 지름길이었고, `unit->base` 대조를 빼면 12걸음에 위반했다 — 유닛이 다른 주소에 재사용된 뒤의 free. 그 지름길은 스레드 혼자 아는 "마지막 블록" 으로 바꿨다: 공유 워드를 읽지 않고, 무효화가 그 스레드의 `memctx_head_put ()` 한 자리다.)

## 왜 성립하나 (코드 주석 "why a late free is safe" 와 같은 논증)
스레드 T 가 주소 p 를 free 하다가 머리의 첫 워드에서 **자기 자신**을 읽었다면, T 는 지금 그 머리의 블록을 쥐고 있고 free 가 시작되기 전부터 쥐고 있었다(그 워드에 T 를 쓰는 것은 T 뿐이고, T 는 지금 free 중이다). 그러면 그 블록의 세그먼트는 그동안 내내 매핑돼 있었고(쥔 블록이 있는 세그먼트는 은퇴하지 않는다) 유닛은 같은 1 MiB 를 서술했으므로, 페이지 맵으로 닿은 유닛은 p 의 유닛이고 읽은 페이지 바이트는 T 의 블록이 잡힐 때 쓰인 값이다. 자기 자신이 아니면 더 읽지 않는다. 은퇴한 세그먼트의 주소는 페이지 바이트가 DEAD 라 거기서 끝난다 — 유닛이 페이지 맵에 남아 있으므로 "우리 것 아님" 으로 새지 않는다.

## 모델이 보지 않는 것
- **청크 헤더의 내용.** `FreeRead` 뒤의 세대(epoch) 비교는 모델 밖이다. 같은 주소가 같은 세대에 다시 깎인 경우의 늦은 free 는 구별하지 못한다(memory_context.h 계약에 적힌 한계) — 큰 청크 블록의 안쪽 주소는 머리의 표시(`MEMCTX_HEAD_LARGE`)로 청크 헤더를 읽기 전에 걸러진다(단위 `memory_context.row_coalesce` C3, `api` T21).
- **ROW 세그먼트.** 페이지 바이트가 ROW 면 아무것도 읽지 않는다 — 걸음이 없다. ROW 세그먼트도 은퇴하지만 주소는 내놓지 않는다(`CAP` 은 GENERAL 전용 세그먼트뿐 — 코드 규칙, 단위 `buddy` B3·B7·B14).
- **전용 세그먼트의 모양**(1 MiB 초과 — 첫 유닛·안쪽 공유 유닛·끝 유닛; 모델은 유닛 하나의 수명만 본다, 단위 `buddy` B5·B14), **은퇴 상한의 개수**(64 — `CAP` 은 "내놓을 수 있다" 만), **`mmap`/`mprotect` 실패 경로**, **큰 청크의 링크 워드**(머리 다음 칸 — 다른 머리의 주소라 스레드 상태와 같지 않다는 가정에 든다), **페이지의 상주/반환 상태**(FREE·MIXED·RETURNED — 순수 집계·선호 순서, 단위 `buddy` B1·B2 의 불변조건 검사기가 본다), **스레드 캐시 상한·서버 카운터**(단위 `buddy` B8·B12).
- **private 힙 쪽.** `NoLea` 는 "우리 것 아님 판정이 나지 않는다" 까지다 — 판정이 난 뒤 private 힙이 그 주소로 무엇을 하는지는 모델 밖(`limit_cap.cfg` 의 한계가 닿는 곳).
- 풀 락 아래의 여러 저장을 한 걸음으로 뒀다(`Get`·`Put`). 락 없는 독자에게 보이는 순서가 의미를 갖는 세그먼트 발행·제거, 붙이기·떼기만 걸음을 나눴다.

## 가정
- 머리의 첫 워드가 빈 블록의 리스트 링크(다른 머리의 주소)일 때 그것이 어떤 스레드 상태의 주소와도 같지 않다(다른 매핑의 다른 객체) — 모델은 "스레드 아님" 으로 둔다.
- 코드 대조(trace validation)는 하지 않았다 — 모델 안에서만. 같은 경로를 실제 코드로 지나는 단위: `unit/base/memory_context.buddy` B7(늦은 free 5종을 PROT_NONE 아래에서)·B11(스레드 4 + 늦은 free 스레드 + trim 스레드)·B13(마지막 블록).

## 실행
```
cd ~/dev/docs/dev4-review-workspace
taskset -c 24-27 python3 tools/tla/tlc_run.py tla/base/memctx_buddy/MemCtxBuddy.tla --config tla/base/memctx_buddy/after.cfg --expect ok --workers 4 --timeout 2400
taskset -c 24-27 python3 tools/tla/tlc_run.py tla/base/memctx_buddy/MemCtxBuddy.tla --config tla/base/memctx_buddy/after_cap.cfg --expect ok --workers 4 --timeout 3600
for c in limit_cap before_unmap before_early_revive before_forget before_inblock; do taskset -c 24-27 python3 tools/tla/tlc_run.py tla/base/memctx_buddy/MemCtxBuddy.tla --config tla/base/memctx_buddy/$c.cfg --expect violation --workers 4; done
```
