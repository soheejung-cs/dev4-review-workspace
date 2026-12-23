# log_flush_wakeup — 로그 플러시 데몬이 잠드는 틈에 온 깨움
- 대상: `waiter::wakeup/wait_for`(thread_waiter.cpp), `looper::put_to_sleep`(thread_looper.cpp), `log_get_log_group_commit_interval`·`log_flush_execute`·`log_wakeup_log_flush_daemon`·`log_release_commit_waiters`(log_manager.c), `logpb_flush_pages`(log_page_buffer.c). develop f19718665.
- 성질 `NoStall`: 데몬이 자고 요청 표시가 서 있는데 깨우러 가는 커밋이 없는 상태가 없다(그 상태는 1초 시한만 푼다).
| cfg | 뜻 | 기대 | 결과(커밋 세션 3) |
|---|---|---|---|
| before | 지금 코드 | 위반 | 위반, 10걸음 |
| recheck_only | 잠들기 직전 표시만 다시 읽음, `m_status` 는 보통 변수 | 위반 | 위반, 11걸음(상태 쓰기가 표시 읽기보다 늦게 보임) |
| after | 다시 읽기 + `m_status` 를 순서가 보장되는 원자 변수로 | 성립 | 성립, 서로 다른 상태 345,366 |
- 보지 않는 것: 병합 창(log_commit_batch), 비동기·그룹 커밋, 시한 깨움, 정지(stop). 실제 실행 기록과의 대조(trace validation)는 하지 않았다.
