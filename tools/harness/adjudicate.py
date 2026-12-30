"""Adjudicator: LLM(또는 사람)이 낸 finding 을 결정론적 규칙으로 판정한다 — Metis triage 의 'obligation + deterministic gate' 미러.

finding 형식(JSON): {id, layer:'설계'|'코드', file, line, claim, evidence:[file:line...], rule_ids:[...], severity}
판정: valid | invalid | inconclusive | withheld. 과신 금지 — 의무 증거가 없으면 valid 로 올리지 않는다.
withheld = 맞을 수 있지만 게시하지 않는다(주석 제안이 comment_basis 기준 미달 — 사용자 지시 2026-10-27).
"""
import os, re, subprocess
from typing import Dict, List, Tuple
from .codegraph import CodeGraph
from . import rule_ids as RI
from . import root_cause as RCM   # 근본 원인 칸·덧붙이기 게시·CERT 등급(harness/근본원인-우선.md, 2026-12-16)


def _ref_ok(e, check):
    m = re.match(r'([^:\s]+):(\d+)', e)
    return bool(m) and check(m)

def _line_exists(repo: str, file: str, line: int) -> bool:
    p = os.path.join(repo, file)
    if not os.path.isfile(p): return False
    with open(p, 'rb') as f:
        return sum(1 for _ in f) >= line

def _base_rev(repo: str) -> str:
    """기준 rev: worktree HEAD 와 upstream/develop 의 merge-base (없으면 origin/develop). 실패하면 ''."""
    for ref in ('upstream/develop', 'origin/develop'):
        r = subprocess.run(['git', '-C', repo, 'merge-base', 'HEAD', ref], stdout=subprocess.PIPE, stderr=subprocess.PIPE, universal_newlines=True)
        if r.returncode == 0 and r.stdout.strip(): return r.stdout.strip()
    return ''

def _line_exists_at(repo: str, rev: str, file: str, line: int) -> bool:
    """rev 의 file 에 line 번째 줄이 있나 — baseline 근거 해석용 (worktree 는 head 라 git show 로 본다)."""
    if not rev: return False
    r = subprocess.run(['git', '-C', repo, 'show', f'{rev}:{file}'], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, universal_newlines=True)
    return r.returncode == 0 and line <= r.stdout.count('\n') + 1

# develop 과의 관계를 주장하는 문구 — 기준 소스를 읽은 근거(baseline) 가 있어야 valid (PR#8022 답변 대조 2026-10-06: 4건이 헛지적)
BASELINE_WORDS = r'develop|기준선|회귀|regress|하나만 고|새로 (도입|생긴|들어)|그대로 옮'
RESULT_SAME_WORDS = r'결과\s*(?:행|값|집합)?\s*(?:은|는|이|가)?\s*(?:같|동일|바뀌지\s*않|달라지지\s*않|변하지\s*않)|오답(?:은|이)?\s*(?:없|나지\s*않|생기지\s*않)|results?\s+(?:is|are)\s+(?:the\s+)?(?:same|unchanged|identical)'   # H-116 ⑥
DOUBLE_PASS_WORDS = r'두 번 (?:재작성|재번역|번역|돈다|도는)|두 번째 (?:재작성|패스|재번역)|이중 재작성|pt_to_upd_del_query|재진입 관문'   # #141 — 같은 문장을 두 번 고치는 경로
# 도달 가능성 주장 — 실패 조건의 생산자까지 읽은 근거(reach_trace) 가 있어야 valid
REACH_WORDS = r'닿는|닿을|도달|보이는 경로|사용자에게 보이|사용자가 받는|reachab|행 경로는 .* 낸다'

def _in_diff(changed: Dict[str, List[int]], file: str, line: int, slack: int = 3) -> bool:
    return any(abs(l - line) <= slack for l in changed.get(file, []))

def adjudicate(repo: str, g: CodeGraph, changed: Dict[str, List[int]], findings: List[Dict], rules_text: str,
               git_repo: str = '', base_rev: str = None) -> List[Dict]:
    """repo: head 의 파일을 읽는 디렉터리(worktree). git_repo: git 명령을 돌릴 리포(기본 repo) — precheck 처럼 repo 가 git 체크아웃이
    아닌 임시 디렉터리일 때 엔진 리포를 준다. base_rev: 기준 rev(merge-base) 를 이미 알면 준다(없으면 git_repo 의 HEAD 로 구한다)."""
    out = []
    git_repo = git_repo or repo
    rule_ids = RI.known_ids(rules_text)   # 판정 행의 ID 전부(MEAS-R-26·A01·PRIO-04.5 꼴 포함) + 문장 속 인용 — H-28
    base_rev = _base_rev(git_repo) if base_rev is None else base_rev
    for f in findings:
        obligations = {'anchor_exists': False, 'anchor_in_diff': False, 'evidence_resolves': False, 'rule_known': False, 'graph_supports': None, 'why_present': False, 'proposal_present': False, 'verified_if_error': True}
        status = 'inconclusive'; reasons = []
        file, line = f.get('file'), int(f.get('line') or 0)
        claim = (f.get('claim') or '')
        why = (f.get('why') or '').strip()
        obligations['why_present'] = len(why) >= 40 and not why.startswith(f.get('claim', '')[:20])
        if not obligations['why_present']: reasons.append('why(왜 문제가 되는지) 가 없거나 claim 반복 — 결과·영향·근거를 적어야 한다')
        prop = (f.get('proposal') or '').strip()
        obligations['proposal_present'] = len(prop) >= 20
        if not obligations['proposal_present']: reasons.append('proposal(제안+예시) 없음 — 무엇을 어떻게 고치라는지와 예시를 적어야 한다')
        ERROR_WORDS = r'데드락|deadlock|크래시|crash|SIGSEGV|누수|leak|오답|wrong|silently|UB|undefined|경합|race|double free|use-after-free|미초기화|uninitializ|무한|hang'
        if re.search(ERROR_WORDS, claim + ' ' + (f.get('why') or ''), re.I):
            v = f.get('verification') or {}
            # model(TLA+ 반례)은 명세 디렉터리(artifact)가 있어야 확인으로 센다 — skills/harness-review/tla.md §5 (2026-11-10)
            obligations['verified_if_error'] = bool((v.get('result') or '').strip()) and (
                v.get('method') in ('static', 'dynamic') or (v.get('method') == 'model' and bool(v.get('artifact'))))
            if not obligations['verified_if_error']:
                reasons.append('에러 우려인데 verification(static/dynamic 확인 결과, 또는 artifact 가 있는 model) 없음 → severity 를 question 으로 내림')
                f['severity'] = 'question'
        # '결과(행)는 같다·오답은 없다' 를 정적으로만 결론 내면 표시한다(H-116 ⑥, 자가진화 #141) — 11-17 평가 기준점 PR#8375 에서
        # 판정 둘이 DML 두 번 재작성 경로를 짚고도 '결과 행은 바뀌지 않는다' 고 정적으로 결론 내, SA 재현으로 확정된 오답을 놓쳤다.
        # 그 주장으로 중요도를 낮췄을 수 있으면(높음이 아니면) 사람이 판정하게 needs_judgment 로 올린다.
        # 결과 동일 문구 없이 두 번 재작성 경로만 짚고 정적으로 끝낸 것(평가 기준점 G4-1)도 같다 — 그 경로에서 사용자 조건이 사라지는지는 재현해야 안다.
        _nodyn = (f.get('verification') or {}).get('method') != 'dynamic'
        if _nodyn and re.search(RESULT_SAME_WORDS, claim + ' ' + why, re.I):
            obligations['result_same_verified'] = False
            f['result_same_unverified'] = True
            reasons.append("'결과 동일·오답 없음' 을 동적 확인 없이 단정 — 결과 동일 주장 미확인(develop·PR 에 같은 SQL 을 돌려 확인하거나 질문으로)")
        elif _nodyn and re.search(DOUBLE_PASS_WORDS, claim + ' ' + why):
            obligations['result_same_verified'] = False
            f['result_same_unverified'] = True
            reasons.append('같은 문장을 두 번 재작성하는 경로를 짚었는데 결과 영향을 재현하지 않았다 — 사용자 조건 흡수·소실을 SQL 재현으로(자동 파라미터화 끈 설정 포함, #141)')
        if file and line and _line_exists(repo, file, line): obligations['anchor_exists'] = True
        else: reasons.append('anchor file:line 이 저장소에 없다')
        if obligations['anchor_exists'] and _in_diff(changed, file, line): obligations['anchor_in_diff'] = True
        elif f.get('layer') == '코드': reasons.append('anchor 가 diff 밖(±3줄) — 이 PR 이 도입한 결함인지 증명 안 됨')
        ev = f.get('evidence') or []
        ok = 0
        for e in ev:
            m = re.match(r'([^:\s]+):(\d+)', e)
            if m and (m.group(1) == 'pr-body' or _line_exists(repo, m.group(1), int(m.group(2)))): ok += 1
        obligations['evidence_resolves'] = bool(ev) and ok == len(ev)
        if not obligations['evidence_resolves']: reasons.append(f'evidence {ok}/{len(ev)} 해석됨')
        # 지적이 이름 붙여 부르는 함수들이 그래프에 실제로 있나 — 팩 밖 이름을 지어낸 finding 을 잡는다 (2026-09-30)
        names = {n for n in re.findall(r'`?\b([a-z_][a-z0-9_]{3,}) ?\(\)', claim + ' ' + why + ' ' + prop)}
        if names:
            known = {n for n in names if g.db.execute('SELECT 1 FROM functions WHERE name=? LIMIT 1', (n,)).fetchone()}
            obligations['mentions_resolve'] = (len(known), len(names))
            if len(known) < len(names): reasons.append(f'언급한 함수 중 그래프에 없는 것: {sorted(names - known)[:6]} (팩 밖·오타·매크로 생성?)')
        # 기준선 주장: "develop 은 X 였다 / 이 PR 이 바꿨다·하나만 고쳤다" 는 기준 rev 의 코드를 읽은 file:line 이 있어야 한다.
        # 2026-10-06 PR#8022 — 셀 비대칭(1903)·날짜 오류 코드(h:101)·IMPLICIT JSON(7470) 지적이 모두 기준 코드를 읽지 않아 작성자가 반박했다.
        text = claim + ' ' + why
        obligations['baseline_ok'] = True
        if re.search(BASELINE_WORDS, text, re.I):
            b = f.get('baseline') or {}
            bev = b.get('evidence') or []
            bok = [e for e in bev if _ref_ok(e, lambda m: _line_exists_at(git_repo, base_rev, m.group(1), int(m.group(2))))]
            obligations['baseline_ok'] = b.get('claim') in ('same', 'differs', 'new') and bool(bev) and len(bok) == len(bev)
            if not obligations['baseline_ok']:
                reasons.append(f'develop 과의 관계를 주장했는데 baseline(기준 rev {base_rev[:9] or "?"} 의 file:line, claim same/differs/new) 이 없거나 해석 안 됨 {len(bok)}/{len(bev)} — 기준 소스의 같은 함수를 읽고 적어야 한다')
            elif b.get('claim') == 'same':
                # 선재 결함: 작성자는 "develop 과 같다 → 별도 이슈" 로 답한다. 머지 차단·높음으로 올리지 않고 그 사실을 첫 줄에 드러낸다
                f['preexisting'] = True
                if f.get('severity') == 'blocking': f['severity'] = 'non-blocking'; reasons.append('baseline.claim=same(develop 동일) → blocking 을 non-blocking 으로 내림')
                if f.get('importance') == '높음': f['importance'] = '중간'
        # 도달 가능성 주장: 분기 하나가 아니라 그 조건을 만드는 쪽(표 생성·등록·호출자 전처리)까지 읽었어야 한다.
        # 2026-10-06 PR#8022 — query_evaluator.c:321 의 -1383 이 "사용자에게 보이는 경로" 라 했지만 표 생성(domain_element_type)이 모든 값 타입을 덮었다.
        obligations['reach_ok'] = True
        vdyn = (f.get('verification') or {}).get('method') == 'dynamic' and bool(((f.get('verification') or {}).get('result') or '').strip())
        if f.get('category') in ('버그 가능성', '확인 질문') and re.search(REACH_WORDS, text, re.I) and not vdyn:   # 재현(dynamic)이 있으면 도달은 증명된 것
            rt = f.get('reach_trace') or []
            rok = [e for e in rt if _ref_ok(e, lambda m: _line_exists(repo, m.group(1), int(m.group(2))))]
            obligations['reach_ok'] = len(rok) >= 2 and len(rok) == len(rt)
            if not obligations['reach_ok']:
                reasons.append(f'도달 가능성을 주장했는데 reach_trace(실패 조건의 생산자까지 file:line 2곳 이상) 가 없거나 해석 안 됨 {len(rok)}/{len(rt)} — 분기 하나만 보고 "사용자에게 보인다" 고 쓰지 않는다')
        rids = set(RI.normalize(f.get('rule_ids')))
        obligations['rule_known'] = bool(rids) and rids <= rule_ids
        if rids and not obligations['rule_known']: reasons.append(f'모르는 규칙 ID {sorted(rids - rule_ids)}')
        # 그래프 검증: 짝 불균형/경로 주장을 사실과 대조
        if file and line:
            fns = g.functions_in(file, [line])
            if fns:
                from . import reachability as R
                pair = R.latch_pairing(g, fns[0].fid)
                if re.search(r'unfix|누락|leak|누수|짝', claim):
                    obligations['graph_supports'] = any(v > 0 for v in pair.values())
                    if obligations['graph_supports'] is False: reasons.append(f'그래프 상 관문 짝은 균형({pair}) — 주장과 모순(조건 분기 확인 필요)')
        # 근본 원인 칸(harness/근본원인-우선.md) — fix_level·root_cause·pattern_sites·why_not_root, additive_patch 는 [설계 판정] 으로(Q2).
        # root_cause.GRACE_UNTIL 까지는 참고 이유로만 남기고 status 를 바꾸지 않는다(2026-12-30 유예 종료 — 지금은 requery)
        rc_block, rc_note = RCM.finding_check(f)
        reasons += rc_block + rc_note
        obligations['root_cause_ok'] = not rc_block
        # 결정론적 게이트
        if obligations['root_cause_ok'] and obligations['why_present'] and obligations['proposal_present'] and obligations['anchor_exists'] and obligations['evidence_resolves'] and obligations['graph_supports'] is not False and obligations['baseline_ok'] and obligations['reach_ok'] and (f.get('layer') != '코드' or obligations['anchor_in_diff']):
            status = 'valid'
        elif obligations['graph_supports'] is False or not obligations['anchor_exists']:
            status = 'invalid' if not obligations['anchor_exists'] else 'inconclusive'
        # 주석 제안은 두 경우만 게시한다(사용자 지시 2026-10-27): 지금 있는 주석이 코드·동작과 다르다(mismatch),
        # 이 PR 이 새 API 를 만들어 쓰임을 제한하는 계약을 적어야 한다(new_api_contract). 설명 보강·의도 기록은 function_notes 로
        if f.get('category') == '주석 제안':
            basis = f.get('comment_basis')
            obligations['comment_basis_ok'] = basis in COMMENT_BASES and (basis != 'mismatch' or len(ev) >= 2)
            if basis not in COMMENT_BASES:
                status = 'withheld'
                reasons.append(f"주석 제안인데 comment_basis 가 {basis!r} — mismatch(지금 주석이 코드와 다름)·new_api_contract"
                               f"(새 API 의 쓰임 제한)일 때만 게시한다 → withheld(게시 안 함)")
            elif not obligations['comment_basis_ok']:
                status = 'withheld'
                reasons.append('comment_basis=mismatch 인데 evidence 가 2곳 미만 — 그 주석 줄과, 주석과 다른 사실(코드·동작)의 '
                               'file:line 을 함께 적는다 → withheld(게시 안 함)')
        # 통과한 의무도 적는다 — valid 판정에 이유가 비면 "왜 valid 인지" 를 나중에 되짚을 수 없다 (2026-09-30)
        passed = []
        if obligations['anchor_exists']: passed.append(f"anchor {file}:{line} 존재" + (" · diff 안" if obligations['anchor_in_diff'] else " · diff 밖(설계 층)" if f.get('layer') != '코드' else ''))
        if obligations['evidence_resolves']: passed.append(f'evidence {len(ev)}/{len(ev)} 해석')
        if obligations['why_present']: passed.append('why 있음')
        if obligations['proposal_present']: passed.append('proposal 있음')
        if rids and obligations['rule_known']: passed.append(f'rule {sorted(rids)} 규칙집에 있음')
        if obligations['graph_supports'] is True: passed.append('그래프가 관문 짝 불균형을 뒷받침')
        b = f.get('baseline') or {}
        if b and obligations['baseline_ok']: passed.append(f"baseline [{b['claim']}] 기준 rev {base_rev[:9]} 의 {len(b['evidence'])}곳 해석" + (' — 선재 결함(별도 이슈 후보)' if b['claim'] == 'same' else ''))
        if f.get('reach_trace') and obligations['reach_ok']: passed.append(f"reach_trace {len(f['reach_trace'])}곳 해석")
        mr = obligations.get('mentions_resolve')
        if mr and mr[0] == mr[1]: passed.append(f'언급 함수 {mr[1]}개 모두 그래프에 있음')
        v = f.get('verification') or {}
        if v.get('method') in ('static', 'dynamic', 'model') and (v.get('result') or '').strip():
            art = v.get('artifact')
            if art and not os.path.exists(os.path.expanduser(str(art))): reasons.append(f'verification.artifact 경로가 없다: {art}')
            elif art: passed.append(f"verification [{v['method']}] + artifact 존재")
            else: passed.append(f"verification [{v['method']}] 있음" + (' (static 인데 file:line 인용 없음)' if v['method'] == 'static' and not re.search(r'\w+\.(c|cpp|h|hpp):\d+', v.get('result', '')) else ''))
        if f.get('additive_patch'): passed.append('additive_patch — [설계 판정] 으로 게시(원인 자리 → 고친 자리, 사용자 결정 Q2)')
        r = fill_importance(dict(f, status=status, obligations=obligations, reasons=reasons, passed=passed))
        _cm = RCM.cert_mismatch(r)
        if _cm:
            r['needs_judgment'] = True
            r['judgment_basis'] = list(r.get('judgment_basis') or []) + [_cm]
        if r.get('result_same_unverified') and r.get('importance') != '높음':   # 중요도가 채워진 뒤에 본다
            r['needs_judgment'] = True
            r['judgment_basis'] = list(r.get('judgment_basis') or []) + ['중요도가 높음이 아닌데 그 근거가 정적 결과 동일 주장일 수 있다 — 재현 전에는 낮추지 않는다(H-116 ⑥)']
        out.append(r)
    return out

def self_check_build(repo: str, files: List[str], timeout: int = 900) -> Dict:
    """자기 보정 루프의 정적 단계: 변경 파일만 컴파일(빌드 디렉터리의 compile_commands.json 사용). 실패 = finding 이 아니라 하네스가 멈춘다."""
    cc = os.environ.get('HARNESS_COMPILE_COMMANDS', os.path.expanduser('~/dev/build/build_x86_64_release/compile_commands.json'))
    import json
    if not os.path.isfile(cc) or os.path.getsize(cc) < 100:
        # goto 빌드 디렉터리는 compile_commands.json 이 비어 있다(2026-09-17~30 실측) → ninja 오브젝트 타깃으로 대신 컴파일한다.
        # 이 폴백은 빌드 디렉터리가 가리키는 소스(메인 체크아웃)만 컴파일할 수 있다.
        return self_check_ninja(repo, files, timeout)
    src_root = os.path.expanduser('~/dev/sources/cubrid')   # compile_commands 는 원본 소스 경로 기준; 워크트리 파일로 치환해 컴파일한다
    cmds = {os.path.relpath(e['file'], src_root): e for e in json.load(open(cc)) if e['file'].startswith(src_root)}
    res = {}
    for f in files:
        e = cmds.get(f)
        if not e: res[f] = 'no-compile-command'; continue
        cmd = e.get('command') or ' '.join(e.get('arguments', []))
        cmd = re.sub(r'\s-o\s+\S+', ' -o /dev/null', cmd).replace(e['file'], os.path.join(repo, f)) + ' -fsyntax-only'
        r = subprocess.run(cmd, shell=True, cwd=e['directory'], stdout=subprocess.PIPE, stderr=subprocess.PIPE, universal_newlines=True, timeout=timeout)
        res[f] = 'ok' if r.returncode == 0 else r.stderr[-800:]
    return {'ran': True, 'results': res}

def ninja_targets_for(build_dir: str, files: List[str]) -> Dict[str, List[str]]:
    """변경 파일 -> 그 파일을 컴파일하는 ninja 오브젝트 타깃들(sa/cs/cubrid 라이브러리마다 하나씩)."""
    r = subprocess.run(['ninja', '-C', build_dir, '-t', 'targets', 'all'], stdout=subprocess.PIPE, stderr=subprocess.PIPE, universal_newlines=True)
    targets = [l.split(':', 1)[0] for l in r.stdout.splitlines() if l.endswith('.o') or ': ' in l]
    out = {}
    for f in files:
        suffix = '/' + f.replace('src/', '', 1) + '.o' if f.startswith('src/') else '/' + f + '.o'
        out[f] = sorted(t for t in targets if t.endswith(suffix) or t.endswith('/' + os.path.basename(f) + '.o') and ('/' + os.path.dirname(f).split('/')[-1] + '/') in t)
    return out

def remove_objects(build_dir: str, targets: List[str]) -> None:
    """ninja 오브젝트 타깃 파일을 지운다 — 다음 ninja 가 mtime 판단 없이 반드시 다시 굽게."""
    for t in targets:
        p = t if os.path.isabs(t) else os.path.join(build_dir, t)
        try:
            os.remove(p)
        except FileNotFoundError:
            pass

def self_check_ninja(repo: str, files: List[str], timeout: int = 1800) -> Dict:
    """compile_commands 가 없을 때의 컴파일 확인: 빌드 디렉터리의 ninja 로 변경 파일의 오브젝트만 굽는다.
    repo 가 빌드 디렉터리의 소스(메인 체크아웃)가 아니면 컴파일할 수 없어 ran=False."""
    build_dir = os.environ.get('HARNESS_BUILD_DIR', os.path.expanduser('~/dev/build/build_x86_64_release'))
    main_src = os.path.realpath(os.path.expanduser('~/dev/sources/cubrid'))
    if not os.path.isfile(os.path.join(build_dir, 'build.ninja')): return {'ran': False, 'reason': f'build.ninja 없음 ({build_dir})'}
    files = [f for f in files if f.endswith(('.c', '.cpp', '.cc'))]
    if not files: return {'ran': True, 'method': 'ninja', 'results': {}}
    tmap = ninja_targets_for(build_dir, files)
    if os.path.realpath(repo) != main_src:
        # 워크트리(PR head 스냅샷)의 파일: 오브젝트를 굽는 대신 ninja 가 쓰는 컴파일 명령을 그대로 가져와
        # 소스 경로만 워크트리로 바꿔 -fsyntax-only 로 돈다 (include 경로·정의는 빌드 디렉터리 것 그대로).
        res = {}
        for f, ts in tmap.items():
            if not ts: res[f] = 'no-ninja-target'; continue
            outs = []
            for t in ts:
                cmd = subprocess.run(['ninja', '-C', build_dir, '-t', 'commands', t], stdout=subprocess.PIPE, stderr=subprocess.PIPE, universal_newlines=True).stdout.strip().splitlines()
                cmd = cmd[-1] if cmd else ''
                if not cmd or ' -c ' not in cmd: outs.append(f'{t}: 명령 없음'); continue
                cmd = re.sub(r'\s-o\s+\S+', ' -o /dev/null', cmd).replace(os.path.join(main_src, f), os.path.join(repo, f)) + ' -fsyntax-only'
                # 헤더도 워크트리 것으로: -I 가 메인 체크아웃의 src/·include/ 를 가리키면 다른 디렉터리 헤더의 변경
                # (system_parameter.h 의 새 PRM_ID, xasl.h 의 새 필드)이 안 보여 거짓 실패·거짓 통과가 난다(2026-10-16).
                # 서브모듈(cubrid-cci 등)은 워크트리에 체크아웃돼 있지 않을 수 있어 그대로 둔다.
                wt = os.path.realpath(repo)
                cmd = re.sub(r'(-I\s*|-isystem\s*)' + re.escape(main_src) + r'/(src|include)(?=[/\s])', lambda m: m.group(1) + wt + '/' + m.group(2), cmd)
                r = subprocess.run(cmd, shell=True, cwd=build_dir, stdout=subprocess.PIPE, stderr=subprocess.PIPE, universal_newlines=True, timeout=timeout)
                if r.returncode: outs.append(f'{t}: ' + r.stderr[-600:])
            res[f] = 'ok' if not outs else 'FAILED ' + ' | '.join(outs)
        return {'ran': True, 'method': 'ninja-commands (worktree, -fsyntax-only)', 'results': res}
    res = {}; all_targets = []
    for f, ts in tmap.items():
        if not ts: res[f] = 'no-ninja-target'; continue
        all_targets += ts
    if all_targets:
        # 오브젝트를 먼저 지워 반드시 굽게 한다: 이 빌드 트리의 ninja 는 출력 mtime 을 초 단위로 기록해서, 직전 컴파일과
        # 같은 초에 소스가 바뀌면(compile_check 의 커밋 간 체크아웃) "최신" 으로 보고 굽지 않은 채 ok 를 낸다 —
        # 그 낡은 오브젝트가 다음 goto 빌드에 그대로 링크됐다(2026-10-23 CBRD-27660, 30d7e7c27 설치본에 c4da184eb 코드).
        remove_objects(build_dir, all_targets)
        r = subprocess.run(['ninja', '-C', build_dir, '-k', '0'] + all_targets, stdout=subprocess.PIPE, stderr=subprocess.PIPE, universal_newlines=True, timeout=timeout)
        log = r.stdout + r.stderr
        for f, ts in tmap.items():
            if not ts: continue
            failed = [t for t in ts if f'FAILED: {t}' in log]
            res[f] = 'ok' if not failed else 'FAILED ' + ', '.join(failed) + '\n' + '\n'.join(l for l in log.splitlines() if 'error' in l.lower() and f in l)[:800]
    return {'ran': True, 'method': 'ninja', 'targets': all_targets, 'results': res}

# ---- 자기 보정 루프 ----
import json, hashlib, glob

def validate_findings(findings: List[Dict], schema_path: str) -> Tuple[List[Dict], List[Dict]]:
    """finding.json 스키마 검증. 통과/실패로 나누고 실패 이유를 붙인다(재질의 입력).
    검증 전에 rule_ids 를 정리한다 — 판정 행의 ID 칸을 그대로 옮긴 `BR-04/A59` 는 두 ID 로 나눈다(rule_ids.normalize, H-28)."""
    import jsonschema
    schema = json.load(open(schema_path, encoding='utf-8'))
    ok, bad = [], []
    for f in findings:
        if f.get('rule_ids'):
            f['rule_ids'] = RI.normalize(f['rule_ids'])
        errs = sorted(jsonschema.Draft7Validator(schema).iter_errors(f), key=lambda e: list(e.path))
        if errs: bad.append(dict(f, schema_errors=[f'{"/".join(map(str, e.path)) or "<root>"}: {e.message}' for e in errs]))
        else: ok.append(f)
    return ok, bad

def dedup(findings: List[Dict]) -> List[Dict]:
    """배치 간 중복 제거(Metis finding_dedup 의 결정론 부분): 같은 file:line(±2) + claim 앞 40자."""
    seen = {}; out = []
    for f in sorted(findings, key=lambda x: (x.get('file', ''), int(x.get('line') or 0), x.get('claim', ''))):
        key = (f.get('file'), int(f.get('line') or 0) // 3, (f.get('claim') or '')[:40])
        if key in seen: continue
        seen[key] = True; out.append(f)
    return out

DEFAULT_RECORDS_ROOT = '~/dev/docs/claude-workspace'

def records_root(repo_root: str = '') -> str:
    """리뷰 산출물(projects/<JIRA>/repro/ 등)을 두는 디렉터리. 이 리포는 팀이 공유하므로 개인 경로를
    알면 안 된다 — 역할만 알고 값은 밖에서 받는다. 우선순위:
      1) 환경변수 DEV4_RECORDS_ROOT
      2) tools/roster.json 의 "records_root"
      3) DEFAULT_RECORDS_ROOT (이 리포를 만든 사람의 배치, 하위호환)
    반환값은 expanduser 만 하고 존재 여부는 보지 않는다 — 판정은 호출자가 한다."""
    v = os.environ.get('DEV4_RECORDS_ROOT')
    if not v and repo_root:
        try:
            with open(os.path.join(repo_root, 'tools', 'roster.json'), encoding='utf-8') as fp:
                v = json.load(fp).get('records_root')
        except Exception:
            v = None
    return os.path.expanduser(v or DEFAULT_RECORDS_ROOT)

def repro_obligation(repo_docs: str, findings: List[Dict], jira: str = '') -> List[Dict]:
    """valid + blocking 인 코드 finding 은 재현 스크립트(projects/<JIRA>/repro/*) 또는 graph_supports=True 가
    있어야 blocking 을 유지한다 — '재현 없이 결함이라 하지 않는다'.

    단 **'재현이 없다' 와 '재현을 둘 곳을 모른다' 는 다른 상태다.** repo_docs 가 비었거나 그 경로가 없으면
    의무를 평가할 수 없으므로 강등하지 않는다. 예전에는 둘을 같게 취급해, 이 리포만 clone 한 팀원 환경에서
    모든 blocking 이 아무 신호 없이 non-blocking 으로 떨어졌다(2026-09-21). 평가 불가일 때는 severity 를
    그대로 두고 obligations.repro_checked=False 와 이유를 남긴다."""
    checked = bool(repo_docs) and os.path.isdir(repo_docs)
    repros = glob.glob(os.path.join(repo_docs, 'projects', jira or '*', 'repro', '*')) if checked else []
    for f in findings:
        if f.get('status') == 'valid' and f.get('severity') == 'blocking' and f.get('layer') == '코드':
            if f.get('obligations', {}).get('graph_supports'):
                continue
            if not checked:
                f.setdefault('obligations', {})['repro_checked'] = False
                f.setdefault('reasons', []).append(
                    'repro 의무 평가 불가(산출물 디렉터리 %s) → blocking 유지. '
                    'DEV4_RECORDS_ROOT 또는 roster.json 의 records_root 를 설정하라'
                    % (repo_docs or '미설정'))
                continue
            f.setdefault('obligations', {})['repro_checked'] = True
            if not repros:
                f['severity'] = 'non-blocking'
                f.setdefault('reasons', []).append('재현 스크립트도 그래프 증거도 없어 blocking 을 유지할 수 없음 → non-blocking 강등')
    return findings

def requery(bad: List[Dict], adjudicated: List[Dict], out_path: str) -> int:
    """LLM 재질의 입력: 스키마 실패 + inconclusive 를 이유와 함께 한 파일로. 러너가 이 파일이 비어 있지 않으면 1회 재질의한다."""
    items = [{'id': b.get('id'), 'why': b['schema_errors'], 'finding': b} for b in bad]
    items += [{'id': a.get('id'), 'why': a.get('reasons'), 'finding': {k: v for k, v in a.items() if k not in ('obligations', 'reasons', 'status')}} for a in adjudicated if a.get('status') == 'inconclusive']
    json.dump(items, open(out_path, 'w', encoding='utf-8'), ensure_ascii=False, indent=1)
    return len(items)


# ---- 중요도·헤더 ----
IMPORTANCE_EMOJI = {'높음': '🔴', '중간': '🟡', '낮음': '🟢'}
# 주석 제안을 게시하는 두 경우(사용자 지시 2026-10-27) — adjudicate() 가 부른다
COMMENT_BASES = {'mismatch', 'new_api_contract'}
LOW_CATEGORIES = {'주석 제안', '문서 제안'}

def fill_importance(f: Dict) -> Dict:
    """비어 있으면 severity·category 로 채운다: blocking → 높음, 주석/문서 → 낮음, 그 외 → 중간. 버그 가능성은 verification 이 있고 사실로 확인됐을 때만 높음."""
    if f.get('importance'): return f
    cat = f.get('category', ''); sev = f.get('severity', '')
    if sev == 'blocking': f['importance'] = '높음'
    elif cat in LOW_CATEGORIES: f['importance'] = '낮음'
    else: f['importance'] = '중간'   # 확인된 버그라도 non-blocking(조용한 무동작·비결정성)이면 중간; 높음은 blocking 만
    return f

def comment_header(f: Dict) -> str:
    """게시 코멘트 첫 줄: [층] [카테고리] 이모지 — 예) [코드 리뷰] [주석 제안] 🟢"""
    layer = '설계 리뷰' if f.get('layer') == '설계' else '코드 리뷰'
    head = f"[{layer}] [{f.get('category', '확인 질문')}] {IMPORTANCE_EMOJI.get(f.get('importance', '중간'), '🟡')}"
    # 선재 결함은 첫 줄에서 드러낸다 — 작성자가 "develop 도 같다" 로 답하고 끝나는 왕복을 줄인다 (2026-10-06)
    return head + (' (develop 동일 — 별도 이슈 후보)' if f.get('preexisting') or (f.get('baseline') or {}).get('claim') == 'same' else '') + RCM.additive_header(f)
