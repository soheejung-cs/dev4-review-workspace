# bind_dir_handover — 기준 항목 재컴파일 때 바인드 변형 목록 넘겨주기 (PR#9055, CBRD-28654)

대상 함수: `src/query/xasl_cache.c` `xcache_insert ()`(재컴파일 갈래)·`xcache_bind_variant ()`. PR 헤드 `68b6f0042`, base `ce3460333`.
`FIX = FALSE` 는 develop(넘겨주기·기다리기 없음), `FIX = TRUE` 는 PR 헤드.

## 대응표
| 행동 | 코드(68b6f0042) |
|---|---|
| R1 old → TO_BE_RECOMPILED | xasl_cache.c:2156-2158 |
| R2 new 의 `bind_dir_pending` 켜고 삽입 | :2009, :2013 |
| R3 old 의 mutex 아래 `bind_dir` 떼기 | :2074-2077 |
| R4 new 의 mutex 아래 붙이고 pending 끄기 | :2079-2083 |
| R5 old → WAS_RECOMPILED | :2086-2105 |
| CFind 조회(WAS 는 못 찾음, 둘 다 있으면 어느 쪽이든) | :3346, compare_key :1002-1022 |
| CLock mutex 잡고 pending·재컴파일 플래그 검사, 바쁘면 재시도(Tries 넘으면 NOT_FOUND) | :3362-3380 |
| CUse 목록 사용, 없으면 새로 만들기, unlock | :3383-3400, :3512 |

## 성질
- `OneDir`: 한 세대에 목록은 언제나 하나(old·new·넘기는 중 중 하나만).
- `Kept`: 재컴파일이 끝나면 new 가 그 세대의 첫 목록을 갖고 old 는 비어 있다.

## 결과 (클라이언트 2, Tries 2)
| cfg | 기대 | 결과 |
|---|---|---|
| before_d0 / before_d1 | 위반 | 위반(depth 7 / 5) — new 에 빈 목록이 새로 생김 |
| after_d0 / after_d1 | 성립 | 성립(3,213 상태, depth 20) |

## 모델이 보지 않는 것
- 재컴파일 오류 경로(:2089-2101 "unexpected flag", assert(false) 갈래) — 넘겨준 뒤 이 경로로 가면 목록이 new 와 함께 해제되고 old 는 빈 채로 플래그만 풀린다.
- 동시 재컴파일러 둘, DDL·축출(mark_deleted), 목록 내용(번호·등록) — 목록은 정체성(id)만 본다.
- 코드 대조(trace validation)는 하지 않았다 — lock-free 해시맵을 단위에서 띄워야 해 비용이 크다. "모델 안에서만" 확인.
