# memctx_free — 컨텍스트 주소의 free 가 무엇을 읽고 나서 움직이는가

- 이슈: CBRD-28848, PR #9229 리뷰 대응(리뷰어 지적: 다른 스레드의 `MEMCTX` 를 따라가 읽는다 / GENERAL 런을 병합한 뒤의 늦은 free 가 값의 바이트를 블록 헤더로 읽는다). 2026-12-15 (.50).
- **before = `09b45889b`**(PR head), **after = `54cf293bd`**(로컬 브랜치 `CBRD-28848-fix`).
- 대상 함수: `memctx_free_checked ()`·`memctx_free_in_slot ()`·`memctx_ptr_slot ()`·`memctx_block_thread ()`(memory_context.h), `memctx_free_checked_slow ()`·`memctx_block_get ()`·`memctx_block_put ()`·`memctx_return_runs ()`·`memctx_global_get ()`·`memctx_coalesce ()`(memory_context.c).
- 형제 명세 `../memctx/MemCtxBackend.tla` 는 런 할당기·집계와 **ROW 값**의 늦은 free 를 본다. 이 명세는 **GENERAL 청크**의 free 검사만 떼어 작게 본다(스레드 2, 슬롯 3).

## 무엇을 모델로 했나
범위 = 슬롯 3개. 런 = [시작 슬롯, 길이], 헤더는 첫 슬롯. 스레드는 런을 받고(`GetLocal` 캐시 / `GetGlobal` 범위: 맞는 것·새 슬롯·병합 뒤 다시), 놓고(`Put`: 캐시에 두거나 반환), 캐시를 비운다(`Trim`).
반환은 세 걸음(`RetUnhead` 표에서 머리 표시를 내림 — after 만, `RetMadv` 페이지 반환 → 0, `RetPush` 잠금 아래 자유 목록). 컨텍스트가 놓은 런의 시작 슬롯은 `stale` 에 남고, **어느 스레드든 언제든** 그 주소를 free 할 수 있다.

| 모델 행동 | 코드 |
|---|---|
| `Install` | `memctx_block_attach ()` — `blk->epoch`, 마지막에 `owner_ts` |
| `GetGlobal` 의 `head' = TRUE` | `memctx_block_get ()` — 범위에서 받은 런의 헤더를 쓴 뒤 `memctx_slot_set (…, kind \| MEMCTX_SLOT_HEAD)` |
| `Put` | `memctx_block_put ()` — `owner_ts = NULL` 먼저 |
| `RetUnhead`·`RetMadv`·`RetPush` | `memctx_return_runs ()` — `memctx_slot_set (…, kind)` → `MADV_DONTNEED` → 잠금 아래 push |
| `FreeBefore` | 09b45889b `memctx_free_checked ()` — `blk->kind`, `blk->owner`, `ctx->ts` |
| `FreeLoad` → `FreeRead` | 54cf293bd `memctx_ptr_slot ()`(표 한 바이트) → `memctx_block_thread ()`(헤더 한 워드, 값 비교) |

## 결과 (TLC 2.19 / tla2tools v1.7.4, `taskset -c 24-27`, workers 4)
| cfg | 기대 | 결과 | 뜻 |
|---|---|---|---|
| `before_hdr.cfg` | 위반 | `NoBadHdr` 위반, 14걸음 | 병합된 런 안쪽이 된 옛 시작 슬롯을 헤더로 읽는다(리뷰어 지적) |
| `before_ctx.cfg` | 위반 | `NoBadCtx` 위반, 5걸음 | 다른 스레드가 쥔 런의 `blk->owner` 를 따라가 `ctx->ts` 를 읽는다(리뷰어 지적) |
| `after_atomic.cfg` | 성립 | 32,698 상태 | 표를 읽고 헤더를 읽는 것이 한 걸음이면: 값의 바이트를 읽는 일이 없다 |
| `after.cfg` | 성립 | 171,903 상태 | 두 걸음(코드 그대로): `HeadIsHeader`·`HeadsAreRuns`·`OwnerHolds`·`OnePlace`, 다른 스레드의 컨텍스트를 읽지 않고 값을 헤더로 믿고 움직이지 않는다 |
| `after_word.cfg` | 위반 | `NoWordD` 위반, 15걸음 | **남는 틈**: 아래 |

## 남는 틈 — after_word
스레드 A 가 표에서 "머리" 를 읽은 뒤 헤더 워드를 읽기 전에, 그 런을 쥔 스레드 B 가 런을 반환하고(머리 내림 → 페이지 반환 → 자유 목록) 누군가 병합된 더 긴 런을 받아 그 슬롯에 값을 쓰면,
A 가 읽는 한 워드(`owner_ts` 자리)는 값의 바이트다. A 는 그것을 자기 스레드 상태의 주소와 **값으로 비교**하므로, 그 8바이트가 우연히 같은 주소일 때만 더 읽는다.
조건이 셋 겹친다: ① A 의 free 가 이미 계약 위반(다른 스레드가 쥔 런에 대한 늦은 free) ② 표 적재와 워드 읽기 사이(명령 두세 개)에 `madvise`·잠금·병합이 끝남 ③ 64비트 값 일치.
before 는 ①만으로 임의 주소를 컨텍스트로 읽었다. 표를 다시 읽는 재확인은 넣지 않았다 — 핫패스(`db_private_free ()`)에 적재 하나를 더하고도 ABA 를 완전히 닫지 못한다.

## 가정
- 헤더 워드의 값 일치(③)는 일어나지 않는 것으로 본다(`after.cfg` 는 `wordD` 를 관찰만 한다).
- 같은 주소가 같은 세대에 다시 깎인 경우의 늦은 free 는 구별하지 못한다(memory_context.h 계약에 적힌 한계) — 모델 밖.
- ROW 슬롯의 free 는 표가 ROW 라 답하면 아무것도 읽지 않는다 — 모델 밖(MemCtxBackend 의 `KindNeverChanges`).
- 코드 대조(trace validation)는 하지 않았다 — 모델 안에서만. 단위 suite `unit/base/memory_context.{request Q4b, row_coalesce C3, api T21}` 가 같은 경로를 실제 코드로 지난다.

## 실행
```
python3 tools/tla/tlc_run.py tla/base/memctx_free/MemCtxFree.tla --config tla/base/memctx_free/after.cfg --expect ok --workers 4
```
