# temp_purpose_link_sync — 임시 용도 영구 볼륨(②) 헤더 링크의 내구성과 체크포인트 장벽

- 이슈·PR: CBRD-27626 · CUBRID/cubrid#8961 (2026-12-17 리뷰, `tla_candidates.py` 가 disk_set_link·pgbuf_rv_flush_page·pgbuf_flush_with_wal·disk_format 을 [동시성] 후보로 냄)
- 대상: `disk_set_link ()`(링크 쓰기 → `pgbuf_flush_and_wait ()` → `disk_sync_if_temporary_purpose ()`), `logpb_checkpoint ()`(flush → sync_all → 확장 락 장벽 → 체크포인트 기록), 백그라운드 flush(`pgbuf_bcb_flush_with_wal ()`)
- 실행: `python3 tools/tla/tlc_run.py tla/storage/temp_purpose_link_sync/TempPurposeLinkSync.tla --config tla/storage/temp_purpose_link_sync/<cfg> --expect …`

## 무엇을 모델로 했나
링커 L(확장 락 안에서 헤더 수정·로그 → flush → unfix → fsync → 락 해제), 체크포인트 C(newchkpt_lsa → flush → sync_all(② 제외) → 장벽 → 기록), 백그라운드 flusher F(쓰기 래치가 없을 때 그때의 내용을 복사해 쓴다).
페이지 내용은 버퍼(`ver`)·OS 캐시(`osVer`)·디스크(`diskVer`) 세 자리로, 충돌은 어느 상태에서나 일어날 수 있다고 보고 성질을 상태마다 검사한다. 시작 때 헤더가 이미 dirty 일 수 있다(초기 상태가 고름).
`FIX` = `develop`(링커 fsync 없음, pgbuf_flush) / `nobarrier`(커밋 5 없음) / `noflushwait`(커밋 8 없음, pgbuf_flush) / `pr`(head 6af016814).

| 모델 | 코드 (PR head `6af016814`, base `3ba0ee223`) |
|---|---|
| `LLock`·`LUnlock` | `disk_add_volume ()` 의 `disk_lock_extend ()`/`disk_unlock_extend ()` (disk_set_link 는 그 안에서 불림) |
| `LModify` | `disk_set_link ()` — 쓰기 fix, 링크 변경, `log_append_undoredo_data`, dirty |
| `LFlushOld`·`LFlushOldWait`·`LWokenOld` | develop `pgbuf_flush ()` → `pgbuf_bcb_safe_flush_internal ()`: flush 중이면 그 flush 끝을 기다리고 다시 쓰지 않음 |
| `LFlushWait` | PR `pgbuf_flush_and_wait ()` (page_buffer.c) — dirty 또는 flushing 인 동안 되풀이 |
| `LSync` | `disk_sync_if_temporary_purpose ()` → `fileio_synchronize ()` |
| `FStart`·`FEnd` | `pgbuf_bcb_flush_with_wal ()` — flushing 표시·dirty 해제·복사, 쓰기 |
| `C1` | `logpb_checkpoint ()` LOG_CS 안 newchkpt_lsa |
| `C2` | `pgbuf_flush_checkpoint ()` — 쓰기 래치가 없으면 flush, 남으면 redo LSA 가 그 앞 |
| `C3` | `fileio_synchronize_all ()` / 볼륨별 `dwb_synchronize ()` — ② 건너뜀(develop DWB 켬: DWB 에 ② 페이지가 없어 사실상 같음) |
| `C4` | `disk_lock_extend (); disk_unlock_extend ();` (커밋 5, SERVER_MODE) |
| `C5` | 체크포인트 기록 |

## 성질
- `NoCkptPassesUnsyncedLink` — 체크포인트 기록이 링크 로그를 지나가면(그 레코드가 newchkpt_lsa 앞, 페이지를 dirty 로 남기지 않음) 그 순간 링크 페이지가 디스크에 있다(바로 충돌해도 링크를 잃지 않는다).
- `LinkSurvivesCrash` — 링커가 끝난 뒤 체크포인트가 링크를 지나갔으면 디스크의 헤더가 새 링크다.

## 모델이 보지 않는 것
볼륨 추가 실패 롤백의 `pgbuf_rv_flush_page ()`(같은 꼴 — 락 안 flush_and_wait + sync 라 같은 행동으로 본다), 체크포인트 둘 이상, flush 실패·fsync 실패, DWB 를 거치는 데이터 볼륨, 로그 자체의 내구성(WAL 로 링크 레코드는 페이지보다 먼저 내구화된다고 가정).
코드 대조(§3-T)는 하지 않았다 — 체크포인트 데몬·백그라운드 flusher 가 있는 서버 경로라 단위 seam 으로 끊기 어렵다. 결론은 "모델 안에서만".

## 결과
| 날짜 | 대상 | cfg | 판정 | 상태(생성/고유) | 깊이 | 시간 | 도구 |
|---|---|---|---|---|---|---|---|
| 2026-12-17 (.50) | develop | develop.cfg | **NoCkptPassesUnsyncedLink 위반**(기대대로, C9 구멍) | 268 / 147 | 10 | 6.0s | TLC2 2.19 (tla2tools v1.7.4) |
| 2026-12-17 (.50) | PR − 커밋 5 | nobarrier.cfg | **NoCkptPassesUnsyncedLink 위반**(기대대로) — 링커 flush 뒤 fsync 전에 체크포인트가 지나감 | 190 / 102 | 10 | 6.0s | 같음 |
| 2026-12-17 (.50) | PR − 커밋 8 | noflushwait.cfg | **LinkSurvivesCrash 위반**(기대대로) — F 가 옛 헤더를 쓰는 중 링커가 기다리기만 하고 새 헤더를 쓰지 않고 fsync | 457 / 252 | 17 | 5.1s | 같음 |
| 2026-12-17 (.50) | PR head 6af016814 | pr.cfg | **전부 성립**, 교착 없음 | 188 / 102 | 12 | 5.0s | 같음 |
