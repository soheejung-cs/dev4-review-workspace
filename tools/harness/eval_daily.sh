#!/bin/bash
# eval_daily.sh — 리뷰 하네스 평가 과제를 하루 1회 돌리고 채점한다(사용자 결정 2026-12-16 Q5 "채점 하루에 한번 진행해").
#   eval_daily.sh [--max N] [--score-only] [--dry] [--date YYYYMMDD]
#   하는 일 (harness/평가.md §3-1)
#     1. 과제(harness/evals/tasks.jsonl)를 (pr, head) 묶음으로 나눠, 지금까지 시도가 가장 적은 묶음부터 N 개(기본 1)를 고른다
#        — 하루 1묶음씩 돌아가며 날마다 시도가 쌓여 pass@k·pass^k 의 k 가 날 수만큼 자란다.
#     2. 묶음마다 head 객체가 없으면 받아 온다(git fetch upstream <sha> — 작업 트리·브랜치는 바꾸지 않는다).
#        HARNESS_EVAL_PR=<pr> 로 `run full --sha <head> --base <merge-base>` → 헤드리스 claude 가 harness-review 절차 2~5(판정까지).
#        평가 리뷰는 게시하지 않는다(--disallowedTools 로 게시 명령을 막는다). 같은 묶음의 다른 과제는 링크로 같은 시도를 본다.
#     3. eval_score 로 전체 시도를 채점 → $RUNS/score-<날짜>.{txt,json}, $RUNS/history.tsv 에 한 줄.
#   산출: $RUNS/<과제 id>/<날짜>/…(리뷰 산출물), $RUNS/score-<날짜>.*, $RUNS/history.tsv, $RUNS/<날짜>.log
#   부작용: 엔진 리포에 git fetch(객체만). 서버·빌드·CTP 는 건드리지 않는다 — 단위 회귀는 끈다(HARNESS_NO_UNIT=1, goto 와 겹치면 깨진다 H-82).
#           비용: 묶음 하나 = 리뷰 한 번(헤드리스 claude). --max 로 조절한다.
#   예약은 사용자가 한다(이 스크립트는 cron 을 걸지 않는다). 예: 매일 03:10
#     10 3 * * * bash ~/dev/docs/dev4-review-workspace/tools/harness/eval_daily.sh >> ~/dev/utils/harness-eval/daily/cron.log 2>&1
set -u
MAX=1; SCORE_ONLY=0; DRY=0; DATE=$(date +%Y%m%d)
while [ $# -gt 0 ]; do case $1 in
    --max) MAX=$2; shift 2;; --score-only) SCORE_ONLY=1; shift;; --dry) DRY=1; shift;; --date) DATE=$2; shift 2;;
    -h|--help) sed -n '2,18p' "$0"; exit 0;;
    *) echo "모르는 옵션 $1" >&2; exit 1;; esac; done
HERE=$(cd "$(dirname "$0")/../.." && pwd)                 # dev4-review-workspace
TASKS=$HERE/harness/evals/tasks.jsonl
RUNS=${EVAL_RUNS:-$HOME/dev/utils/harness-eval/daily}
REPO=${EVAL_REPO:-$HOME/dev/sources/cubrid}
PY=${PY:-python3.11}
mkdir -p "$RUNS"
exec 9>"$RUNS/.lock"
flock -n 9 || { echo "$(date '+%F %T') 다른 eval_daily 가 돈다 — 건너뜀"; exit 0; }
LOG=$RUNS/$DATE.log

if [ $SCORE_ONLY = 0 ]; then
  # 1. 묶음 고르기 — 시도 수가 적은 묶음부터(같으면 파일 순서)
  mapfile -t SETS < <(cd "$HERE" && $PY - "$TASKS" "$RUNS" "$MAX" <<'EOF'
import json, os, sys
tasks = [json.loads(l) for l in open(sys.argv[1], encoding='utf-8') if l.strip() and not l.startswith('//')]
runs, mx = sys.argv[2], int(sys.argv[3])
groups = {}
for t in tasks:
    groups.setdefault((t['pr'], t['head']), []).append(t['id'])
def trials(ids):
    d = os.path.join(runs, ids[0])
    return len(os.listdir(d)) if os.path.isdir(d) else 0
for (pr, head), ids in sorted(groups.items(), key=lambda kv: trials(kv[1]))[:mx]:
    print(pr, head, ','.join(ids))
EOF
  )
  for g in "${SETS[@]}"; do
    read -r PR HEAD IDS <<< "$g"
    FIRST=${IDS%%,*}
    OUT=$RUNS/$FIRST/$DATE
    if [ -e "$OUT" ]; then echo "$(date '+%F %T') $FIRST $DATE 시도가 이미 있다 — 건너뜀" | tee -a "$LOG"; continue; fi
    if ! git -C "$REPO" cat-file -e "$HEAD^{commit}" 2>/dev/null; then
      FULL=$(gh api "repos/CUBRID/cubrid/commits/$HEAD" -q .sha 2>/dev/null)
      if [ -z "$FULL" ]; then echo "$(date '+%F %T') $FIRST head $HEAD 를 못 찾음 — 건너뜀" | tee -a "$LOG"; continue; fi
      [ $DRY = 1 ] || git -C "$REPO" fetch -q upstream "$FULL" >> "$LOG" 2>&1
    fi
    B=$(git -C "$REPO" merge-base "$HEAD" upstream/develop 2>/dev/null)
    if [ -z "$B" ] && [ $DRY = 0 ]; then echo "$(date '+%F %T') $FIRST merge-base 를 못 구함(head $HEAD) — 건너뜀" | tee -a "$LOG"; continue; fi
    echo "$(date '+%F %T') 과제 $IDS — PR#$PR head $HEAD base ${B:0:9} → $OUT" | tee -a "$LOG"
    PROMPT="/harness-review $PR — 이 리뷰는 PR head 대신 로컬 리비전 $HEAD 를 본다. 절차 1 의 run full 은 이미 돌았다:
산출 디렉터리 OUT 은 \`$OUT\` 아래 run full 이 만든 디렉터리(review_request·preamble 이 있는 곳)다. 절차 2~5 를 그대로 하고, 판정은
\`HARNESS_EVAL_PR=$PR HARNESS_NO_UNIT=1 python3 -m tools.harness.run full --pr $PR --sha $HEAD --base $B --out $OUT --findings <OUT>/findings.json\` 로 돌린다.
팩에 없는 문서는 열지 않는다 — 소스 노트는 known pitfalls 절로만, claude-workspace·examples·references·harness·unit 아래는 열지 않는다.
GitHub 에 아무것도 게시하지 않는다. 마지막 메시지는 findings.adjudicated.json 경로와 지적 수 한 줄."
    if [ $DRY = 1 ]; then echo "[dry] run full --pr $PR --sha $HEAD --base $B --out $OUT ; claude -p …"; continue; fi
    mkdir -p "$OUT"
    ( cd "$HERE" && HARNESS_EVAL_PR=$PR HARNESS_NO_UNIT=1 $PY -m tools.harness.run full --pr "$PR" --sha "$HEAD" --base "$B" --out "$OUT" ) >> "$LOG" 2>&1 \
      || { echo "$(date '+%F %T') run full 실패 — $LOG" | tee -a "$LOG"; continue; }
    ( cd "$HERE" && HARNESS_EVAL_PR=$PR HARNESS_NO_UNIT=1 claude -p "$PROMPT" --output-format json --max-turns 200 \
        --allowedTools "Read" "Grep" "Glob" "Write" "Edit" "Agent" "Skill" "Bash(python3 *)" "Bash(python3.11 *)" "Bash(HARNESS_EVAL_PR=*)" "Bash(git *)" "Bash(ls *)" "Bash(cat *)" "Bash(grep *)" "Bash(mkdir *)" "Bash(diff *)" \
        --disallowedTools "Bash(*review_reply.py*)" "Bash(*post_review*)" "Bash(gh *)" "Bash(git push*)" \
        > "$OUT/claude.json" 2>> "$LOG" ) || echo "$(date '+%F %T') 헤드리스 판정 rc≠0 — $OUT/claude.json" | tee -a "$LOG"
    for id in ${IDS//,/ }; do                                # 같은 (pr, head) 의 다른 과제는 같은 시도를 본다
      [ "$id" = "$FIRST" ] && continue
      mkdir -p "$RUNS/$id" && ln -sfn "$OUT" "$RUNS/$id/$DATE"
    done
  done
fi

# 3. 채점 — 날짜 디렉터리가 시도다(eval_score: <runs>/<과제 id>/<시도>/ 아래 findings*.json)
[ $DRY = 1 ] && exit 0
( cd "$HERE" && $PY -m tools.harness.eval_score --tasks "$TASKS" --runs "$RUNS" --json "$RUNS/score-$DATE.json" ) > "$RUNS/score-$DATE.txt" 2>&1
rc=$?
summary=$(grep '^합계' "$RUNS/score-$DATE.txt" | tr '\n' ' ')
printf '%s\t%s\trc=%s\t%s\n' "$DATE" "$(git -C "$HERE" rev-parse --short HEAD)" "$rc" "$summary" >> "$RUNS/history.tsv"
echo "$(date '+%F %T') 채점 rc=$rc — $RUNS/score-$DATE.txt" | tee -a "$LOG"
tail -n 4 "$RUNS/score-$DATE.txt"
exit 0
