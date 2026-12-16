#!/usr/bin/env python3
"""구현용 컨텍스트 팩 — diff 가 아니라 심볼·키워드·파일로 '손댈 후보 함수' 를 고른다.
사용: python3 -m tools.harness.implement_pack --key CBRD-27369 [--repo ~/dev/sources/cubrid]
        [--symbols fn1,fn2] [--files src/a.c,src/b.c] [--grep "error text,another"] [--out ~/dev/utils/harness-out/impl/<key>]
산출: implement_request[.batchN].md (지시 + plan 스키마 + arch 요약 + 팩), codegraph.sqlite3, arch.json, manifest.json
LLM(세션)은 이 팩만 읽고 plan.json 을 쓴다 — 팩 밖 코드는 "없음" (리뷰 하네스와 같은 규율)."""
import argparse, json, os, re, subprocess, sys, time
from . import codegraph as CG, context_pack as CP, arch_infer as AI

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SRC_EXT = ('.c', '.cpp', '.h', '.hpp', '.cc')


# agent-todo 보드(퍼스널 claude-workspace)가 '재개할 자리' 로 칠할 컨테이너 — 그 키로 하네스 구현을 처음 돌린 곳(사용자 지시 2026-11-17
# "발번 한 곳 기준이 아니라 처음으로 harness implement 를 쓴 곳 기준으로"). 있는 곳에서만, 뒤에서 조용히 — 실패해도 구현을 막지 않는다.
AGENT_BOARD = os.path.expanduser('~/dev/docs/claude-workspace/skills/agent-board/agent_board.sh')

def _impl_home(key):
    # 리모트 컨트롤 세션이면 claude.ai 세션 8자(보드 코멘트 표기와 같다), 터미널만 연 세션이면 로컬 세션 UUID 앞 8자 —
    # 보드는 코멘트 끝의 컨테이너 표기 (.5N) 로 칠하므로 어느 쪽이든 된다(2026-11-17: 세션ID 가 없으면 표지를 건너뛰던 구멍)
    b = os.environ.get('CLAUDE_CODE_BRIDGE_SESSION_ID', '')
    sid = b.split('session_')[-1][:8] if b else os.environ.get('CLAUDE_CODE_SESSION_ID', '')[:8]
    if os.path.exists(AGENT_BOARD) and sid and re.fullmatch(r'CBRD-\d+', key or ''):
        subprocess.Popen(['bash', AGENT_BOARD, 'impl-home', '-s', sid, key], stdout=subprocess.DEVNULL,
                         stderr=subprocess.DEVNULL, start_new_session=True)

def sh(*a, cwd=None):
    return subprocess.run(list(a), stdout=subprocess.PIPE, stderr=subprocess.PIPE, universal_newlines=True, cwd=cwd).stdout

def git_grep(repo, pat, word=True):
    args = ['git', '-C', repo, 'grep', '-n', '-I'] + (['-w'] if word else []) + ['-e', pat, '--', 'src/']
    out = {}
    for line in sh(*args).splitlines():
        f, ln, _ = line.split(':', 2)
        if f.endswith(SRC_EXT): out.setdefault(f, []).append(int(ln))
    return out

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--key', required=True, help='CBRD-n (산출 디렉터리·문서 키)')
    ap.add_argument('--repo', default=os.path.expanduser('~/dev/sources/cubrid'))
    ap.add_argument('--symbols', default='', help='후보 함수 이름, 콤마 구분 (정의 위치를 찾아 그 함수 전체를 팩에)')
    ap.add_argument('--files', default='', help='후보 파일, 콤마 구분 (그 파일의 함수 중 --grep/--symbols 에 걸린 것; 없으면 파일 전체는 넣지 않고 그래프 범위로만)')
    ap.add_argument('--grep', default='', help='본문 키워드(에러 코드·메시지·필드명), 콤마 구분 — 그 줄을 포함하는 함수를 후보로')
    ap.add_argument('--pr', type=int, default=0, help="리뷰 대응: 이 PR 의 '대응 필요' 스레드(리뷰어가 마지막)의 file:line 을 후보로 (review_threads.collect); --files 가 없으면 그 파일들로 제한")
    ap.add_argument('--gh-repo', default='CUBRID/cubrid')
    ap.add_argument('--out', default='')
    ap.add_argument('--budget', type=int, default=12000)
    ap.add_argument('--max-fns', type=int, default=24)
    a = ap.parse_args()
    out = a.out or os.path.expanduser(f'~/dev/utils/harness-out/impl/{a.key}'); os.makedirs(out, exist_ok=True)
    log = lambda m: print(f'[impl-pack] {m}', file=sys.stderr)
    _impl_home(a.key)
    repo = a.repo
    symbols = [s.strip() for s in a.symbols.split(',') if s.strip()]
    greps = [s.strip() for s in a.grep.split(',') if s.strip()]
    files = {f.strip() for f in a.files.split(',') if f.strip()}

    # 1) 후보 줄 수집 — 심볼 줄(정의+호출)과 키워드 줄을 따로 둔다: 심볼의 호출 줄이 키워드 후보로
    #    둔갑하지 않게(2026-09-30 실측: 심볼 20개 + 키워드 7개에 후보 129개, 정의는 잘려 나감)
    sym_hits = {}; kw_hits = {}
    for sym in symbols:
        for f, lns in git_grep(repo, sym).items():
            for ln in lns: sym_hits.setdefault(f, set()).add(ln)
    for kw in greps:
        for f, lns in git_grep(repo, kw, word=False).items():
            for ln in lns: kw_hits.setdefault(f, set()).add(ln)
    thread_hits = {}
    if a.pr:
        from . import review_threads as RT
        data = RT.collect(a.pr, a.gh_repo)
        json.dump(data, open(os.path.join(out, 'threads.json'), 'w'), ensure_ascii=False, indent=1)
        open(os.path.join(out, 'threads.md'), 'w', encoding='utf-8').write(RT.to_md(data))
        for t in data['threads']:
            if t['class'] == '대응 필요' and t['path'] and t['line'] and t['path'].endswith(SRC_EXT):
                thread_hits.setdefault(t['path'], set()).add(int(t['line']))
        log(f"threads: PR #{a.pr} 대응 필요 {sum(1 for t in data['threads'] if t['class']=='대응 필요')}건 -> {len(thread_hits)} files (threads.md 참조)")
        if not files: files = set(thread_hits)
    hits = {}
    for d in (sym_hits, kw_hits, thread_hits):
        for f, lns in d.items(): hits.setdefault(f, set()).update(lns)
    for f in files: hits.setdefault(f, set())
    if not hits: log('후보 없음 — --symbols/--grep/--files 중 하나는 실제로 소스에 있어야 한다'); sys.exit(2)
    # --files 가 있으면 후보는 그 파일들로 제한한다(그래프 범위는 그대로 같은 디렉터리까지)
    if files:
        dropped = {f for f in hits if f not in files}
        if dropped: log(f'--files 밖 히트 {len(dropped)}개 파일은 후보에서 제외 (그래프 범위에만): {sorted(dropped)[:8]}{" …" if len(dropped) > 8 else ""}')
        hits = {f: lns for f, lns in hits.items() if f in files}
        kw_hits = {f: lns for f, lns in kw_hits.items() if f in files}

    # 2) 그래프 범위 = 후보 파일 + 같은 디렉터리 (리뷰 하네스의 changed+1 과 같은 규칙)
    scope = set(hits) | set(files)
    for f in list(scope):
        d = os.path.dirname(f); dd = os.path.join(repo, d)
        if os.path.isdir(dd): scope |= {os.path.join(d, fn) for fn in os.listdir(dd) if fn.endswith(SRC_EXT)}
    g = CG.CodeGraph.build(repo, sorted(scope), os.path.join(out, 'codegraph.sqlite3'), log=log)

    # 3) 후보 함수 — 우선순위: ① 요청한 심볼의 정의 ② 키워드 줄을 포함하는 함수. 상한을 넘으면 ②만 잘린다
    fids = []; changed = {}
    def take(fid):
        if fid in fids: return
        fn = g.function(fid); fids.append(fid); changed.setdefault(fn.file, []).extend(range(fn.start_line, fn.end_line + 1))
    found = set()
    for sym in symbols:
        for (fid, file, s, e) in g.db.execute('SELECT fid,file,start_line,end_line FROM functions WHERE name=?', (sym,)):
            if files and file not in files: continue
            take(fid); found.add(sym)
    missing = [s for s in symbols if s not in found]
    if missing: log(f'정의를 못 찾은 심볼 {len(missing)}개 (이름 오타·다른 디렉터리·매크로 생성 함수?): {missing}')
    n_sym = len(fids)
    for f, lns in sorted(thread_hits.items()):
        for fn in g.functions_in(f, sorted(lns)):
            take(fn.fid)
    for f, lns in sorted(kw_hits.items()):
        for fn in g.functions_in(f, sorted(lns)):
            take(fn.fid)
    if len(fids) > a.max_fns:
        keep = max(a.max_fns, n_sym)
        log(f'후보 {len(fids)}개 > {a.max_fns} — 키워드가 넓다. 심볼 정의 {n_sym}개는 전부, 키워드 후보는 앞 {keep - n_sym}개만 넣고 나머지는 목록으로')
        extra = [g.function(fid).name for fid in fids[keep:]]; fids = fids[:keep]
        changed = {}
        for fid in fids:
            fn = g.function(fid); changed.setdefault(fn.file, []).extend(range(fn.start_line, fn.end_line + 1))
    else: extra = []
    log(f'candidates: {len(fids)} functions ({n_sym} symbol definitions) in {len(changed)} files (graph {len(scope)} files, complete={g.complete()})')

    # 4) 팩 + arch
    pack = CP.build(repo, g, '', os.path.join(ROOT, 'rules'), a.budget, os.path.join(ROOT, 'examples'), changed=changed, label='candidate function')
    bs = CP.batches(pack, a.budget)
    arch = AI.infer(g, fids); risks = AI.detect_risks(arch, g, fids)
    json.dump({'architecture': arch, 'risks': risks}, open(os.path.join(out, 'arch.json'), 'w'), ensure_ascii=False, indent=1)
    open(os.path.join(out, 'arch.mmd'), 'w').write(AI.to_mermaid(arch, risks))
    schema = open(os.path.join(ROOT, 'harness', 'schemas', 'plan.json'), encoding='utf-8').read()
    # 판정꼴 후보 함수(is·can·check·foldable …)의 호출 자리 전부 — 판정을 바꾸면 그 판정을 소비하는 패스 전부가 범위다(H-177, PR#8489)
    from . import call_sites as CS
    cs_md = CS.section(repo, [(fn.file, fn.name, fn.start_line) for fn in (g.function(x) for x in fids) if fn is not None and CS.PRED_NAME.search(fn.name)])
    head = f"""# implement_request — {a.key} (repo HEAD {sh('git','-C',repo,'rev-parse','--short=9','HEAD').strip()}, {time.strftime('%Y-%m-%d')})

## 지시 (구현 계획 — 코드를 쓰기 전에)
1. 아래 컨텍스트 팩만 읽는다. 팩에 없는 코드는 "없음" 으로 적고 추측하지 않는다(더 필요하면 `--symbols/--grep` 을 넓혀 팩을 다시 만든다).
2. **영역 판정 4단계**를 먼저 문장으로: ① 컴포넌트 [A]~[I] ② 불변조건 5개(INV-1~5) 중 흔드는 것 ③ 임계도 Tier-0/1/2 ④ 공유·격리(공유면 불변식·허용 동시성·완화 3요소). "이건 [X] 영역 작업이므로 ~를 고려해야 한다" — 불변조건을 흔들면 구현으로 가지 말고 설계문서로 돌아간다.
3. **대안 2개 이상**과 채택 이유(표). PG/InnoDB/Oracle 은 같은 문제를 어떻게 하나 한 줄.
3-1. **결함 수정이면 원인 먼저**(harness/근본원인-우선.md): `root_cause`(증상 → 원인 사슬·고치는 자리·같은 꼴 `pattern_symbols`·`pattern_sites`·재발 장치), `changes[].role`, 대안표에 `kind` 와 구조안·제거안 행. 바꾸는 코드의 설계는 네 책임이다 — 결함이 구조에서 오면 구조 수정을 먼저 제안하고 증상 자리에 특례를 더하지 않는다. 같은 꼴을 찾는 grep 은 팩 밖이어도 된다.
4. **바꿀 함수 목록**은 팩 안의 `candidate function` 중에서만. 함수마다 무엇을·왜·관문 계약(무엇을 잡고 어디서 놓나, 에러 경로 포함). 팩 밖 함수를 바꿔야 하면 `needs_more_context` 에 이름을 적고 멈춘다.
5. **TC 시나리오**(재현 → 기대) 와 **회귀 위험**(이 변경으로 달라질 수 있는 기존 동작). 성능 경로면 성능규칙집 ID 로 지킬 규칙을 적는다.
6. 산출은 `plan.json` 하나(스키마 아래). 사용자가 plan 을 승인한 뒤에만 코드를 고친다.

## 아키텍처 유추 (arch.json 요약)
- candidate layers: {arch.get('touched_layers')}
- risks: {json.dumps(risks, ensure_ascii=False)[:1500]}
{('- 후보 초과로 팩에 못 넣은 함수: ' + ', '.join(extra)) if extra else ''}
{('- 정의를 못 찾은 심볼: ' + ', '.join(missing)) if missing else ''}
{('- ⚠ 파서가 일부를 잃은 파일(ERROR 줄 비율): ' + json.dumps(g.parse_quality(), ensure_ascii=False)) if g.parse_quality() else ''}

{cs_md}
## plan 스키마 (harness/schemas/plan.json)
```json
{schema}
```
"""
    written = []
    for i, b in enumerate(bs):
        name = 'implement_request.md' if len(bs) == 1 else f'implement_request.batch{i+1}.md'
        open(os.path.join(out, name), 'w', encoding='utf-8').write(head + f"\n## 컨텍스트 팩 ({i+1}/{len(bs)})\n" + b.render()); written.append(name)
    json.dump({'key': a.key, 'repo_head': sh('git','-C',repo,'rev-parse','HEAD').strip(), 'symbols': symbols, 'symbols_missing': missing, 'grep': greps, 'files': sorted(files),
               'candidate_fids': fids, 'n_files_parsed': len(scope), 'codegraph_complete': g.complete(), 'codegraph_parse_quality': g.parse_quality(), 'n_batches': len(bs), 'pr': a.pr or None,
               'harness_git': sh('git','-C',ROOT,'rev-parse','--short','HEAD').strip(), 'created': time.strftime('%Y-%m-%dT%H:%M:%S')},
              open(os.path.join(out, 'manifest.json'), 'w'), ensure_ascii=False, indent=1)
    log(f'written: {written}'); print(out)

if __name__ == '__main__': main()
