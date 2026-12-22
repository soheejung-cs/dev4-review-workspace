# lock_holder_list — 한 잠금 자원의 보유자 목록

- 이슈: CBRD-29239 (2026-12-22, 구현 중 검증). 대상: `src/transaction/lock_manager.c`
- 물음: ① 보유자 목록을 훑지 않고 얻은 답이 훑은 답과 언제나 같은가 ② 함께 쥘 수 없는 잠금이 함께 승인되는 일이 없는가
- 실행: `python3 tools/tla/tlc_run.py tla/transaction/lock_holder_list/LockHolderList.tla --config tla/transaction/lock_holder_list/<cfg>.cfg --expect <ok|violation>`
- `LockTables.tla` 은 `gen_tables.py <lock_table.c>` 가 코드의 `lock_Conv`·`lock_Comp` 에서 만든다. 표가 바뀌면 다시 만든다. 반례는 `show.py out/<cfg>/trace.txt` 로 모드 이름을 붙여 읽는다.

## 모델
한 걸음은 `res_mutex` 안의 구간 하나, 또는 그 밖의 스레드 걸음 하나(자기 목록 보기, 시간 초과, 깨어나기)다. 목록은 `next`·`holder_prev` 포인터 그대로 둔다.

| 행동 | 코드 (base develop e38b91f48) |
|---|---|
| `Look` | `lock_find_class_entry ()` 2200 — `res_mutex` 밖 |
| `Enter` → `NewRequester` | `lock_internal_perform_lock_object ()` 4579 의 `LK_S_FIND_RESOURCE`·`LK_S_NEW_REQUESTER` |
| `Enter` → `Convert` | 같은 함수의 `LK_S_EXISTING_HOLDER` |
| `Release`, `Cleanup`, `Retotal` | `lock_internal_unlock_entry ()` 5341 |
| `Demote` | `lock_internal_demote_class_lock ()` 5580 |
| `Position` | `lock_position_holder_entry ()` 2351 |
| `GrantHolders` | `lock_grant_blocked_holder ()` 3475 |
| `GrantWaiters`, `GrantPartial` | `lock_grant_blocked_waiter ()` 3624, `…_partial ()` 3765 |
| `Timeout`, `Wake` | 대기가 끝난 스레드가 `res_mutex` 를 다시 잡기 전까지의 틈 |
| `MayEnter` (`TURNS`, `EXCLUDE`) | `lock_group::enter ()` — 한 스레드씩, 잠든 주인이 기다리는 자원에는 손님을 받지 않음 |

## 결과 (tla2tools v1.7.4, TLC 2.19)
| cfg | 기대 = 결과 | 서로 다른 상태 | 뜻 |
|---|---|---|---|
| before | 위반 NoConflict | 232,959 | develop: 시간 초과된 대기자를 건너뛰며 그가 쥔 모드를 빼먹는다. **서버에서 재현됨** |
| after | 성립 | 2,073,618 | 수정판, 트랜잭션 3개, IS·S·IX·SCH_M |
| after_weak | 성립 | 1,700,280 | 수정판, 트랜잭션 3개, SCH_S·IS·IX·X |
| after_guest, after_guest_nobu | 성립 | 273,730 / 144,728 | 한 트랜잭션의 스레드 둘, 모든 모드 / BU 를 뺀 모든 모드 |
| after_system | 성립 | 584,832 | 시스템 트랜잭션의 스레드 둘(차례를 지키지 않음) |
| after_noexclude | 성립 | 244,664 | 손님 제한이 없다고 해도 |
| first_system, first_noexclude | 위반 OneEntryPerTran | | 첫 구현(얻기의 훑기를 언제나 생략) — 이 결과로 조건을 좁혔다 |
| wide | 위반 SameAnswer | | 지름길을 모든 모드로 넓히면 BU 에서 틀린다 |
| noprev | 위반 LinksOK | | 이웃의 `holder_prev` 를 맞추지 않으면 |
| reach_short, reach_wait | 위반(도달 확인) | | 지름길과 변환 대기에 실제로 닿는다 |
| before_bu_conflict | 위반 NoConflict | | develop: IS→BU 변환이 기다리는 동안 다른 보유자의 IS 가 가려진다. 닿는 SQL·유틸리티를 찾지 못함, 고치지 않음 |
| before_bu_waiter | 위반 NoMissedGrant | | develop: BU 로 올라간 뒤 기다리던 BU 를 깨우지 않는다. 고치지 않음 |

## 확인하지 않은 것
- 트랜잭션 3개에 여덟 모드를 한꺼번에 넣은 설정은 40분 안에 끝나지 않아 네 모드씩 나눴다.
- 코드 대조(trace validation)는 하지 않았다. after 성립은 모델 안의 결론이다.
- 모델 밖: 행 잠금의 넘기기(`lock_ask_row_handoff ()`), non-2PL 목록, 교착 탐지, 같은 트랜잭션의 대기 줄(`lock_join_existing_wait_train ()`), 스냅샷 내보내기 예외.
