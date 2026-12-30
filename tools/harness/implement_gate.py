#!/usr/bin/env python3
"""구현 게이트 — 워킹트리의 변경이 plan 을 지켰고 깨뜨린 게 없는지 결정론적으로 판정.
사용: python3 -m tools.harness.implement_gate --plan <out>/plan.json [--repo ~/dev/sources/cubrid] [--base <rev>] [--before <out>/codegraph.sqlite3]
검사: (1) 범위 — 바뀐 파일·함수가 plan.changes 안인가  (2) codestyle.sh  (2-1) 주석만의 case fall through(PR#8388)  (3) -fsyntax-only (compile_commands 있으면)
      (4) 관문 짝 — 바뀐 함수의 latch/lock/alloc 카운트가 계획 없이 달라졌나 (before 그래프와 비교)
      (5) 성능 작업이면 structure.json  (6) 수명 있는 상태 — diff 가 구조체에 포인터 필드를 더했거나 plan.lifetime_state 가 있으면
          plan.release_sites 에 그 상태를 놓는 자리 전수의 판정(released/cannot-attach/not-applicable)이 있어야 하고, 그래프가 뽑은
          해제 경로 후보(free·decache·retire·clear·destroy… 이름 + 그 구조체 타입을 쓰거나 새 필드를 만지는 함수) 하나하나가
          release_sites 에 나와야 한다(META-REVIEW PR#7658 — '만드는 곳' 이 아니라 '놓는 곳' 을 전수로, H-33)
      (0-1) plan.develop_repro — 최신 develop 을 새로 빌드한 설치본에서의 재현(rev·BUILD_REV 대조, H-169)
      (2-2) 앞 상태를 er_errid () 로 재는 er_clear () 분기 — 참고(H-181)  (7) NUMERIC 경로 전환이면 performance 악영향 항목 필수(H-180)
      (5-1) 성능 변경(rule_ids)은 CBMC 동치 증명(variant.equiv) 또는 증명 대상이 아닌 이유(variant_exempt) — harness/동치검증-성능변형.md
      (10) 근본 원인 우선(root_cause.plan_issues — 2026-12-30 사용자 결정으로 유예 종료 — 실패) — harness/근본원인-우선.md
      (10-5) 참고: 덧붙이기 신호(additive_signal — 원인 함수가 아닌데 분기·조건 항이 늘면 ⁺) · GCC 경고 강화 head/base diff(gcc_warn)
결과: <out>/gate.json + 표준출력 요약. 실패 = 코드를 고쳐 다시(재질의 1회 규칙은 스킬이 관리)."""
import argparse, sys, json, os, subprocess, sys, tempfile, shutil
import re as _re
from . import codegraph as CG, reachability as R, adjudicate as AD, context_pack as CP
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


import re as _re_mod


def in_plan_scope(file, name, plan_fns):
    """그래프의 함수 이름이 plan.changes 에 있나 — C++ 메서드는 'class::method'(클래스 본문은 'class::?')로 오고,
    plan 토큰은 식별자 단위라 '::' 로 나눈 조각이 모두(‘?’ 제외) 그 파일의 plan 토큰이어야 한다
    (2026-11-18 CBRD-28184: px_scan_trace_handler 메서드 8개가 plan 에 적혀 있는데도 범위 밖으로 걸림)."""
    if (file, name) in plan_fns:
        return True
    # 템플릿 인자는 떼고 본다: 'task<result_type, ST>::initialize' → task, initialize
    bare = name
    while True:
        nb = _re_mod.sub(r'<[^<>]*>', '', bare)
        if nb == bare:
            break
        bare = nb
    parts = [t.strip() for t in bare.split('::') if t.strip() and t.strip() != '?']
    return len(parts) > 1 and all((file, t) in plan_fns for t in parts) or \
        (len(parts) == 1 and '::' in name and (file, parts[0]) in plan_fns)

def sh(*a, cwd=None): return subprocess.run(list(a), stdout=subprocess.PIPE, stderr=subprocess.PIPE, universal_newlines=True, cwd=cwd)

# ---- (6) 수명 있는 상태의 해제 경로 전수 (META-REVIEW PR#7658 → H-33) ----
# 놓는 자리 이름 — 같은 계약(이 상태를 놓는다)을 지켜야 하는 함수들. 'final' 은 *_final (xcache_final 등)
RELEASE_NAME = _re.compile(r'(^|_)(free|decache|retire|clear|destroy|finalize|final|cleanup|dealloc|release|reset|drop|uninit)(_|$)')
PTR_MEMBER = _re.compile(r'^\s*(?:(?:const|struct|unsigned|signed|volatile|class)\s+)*[A-Za-z_][\w:<>]*\s*\*+\s*(?:const\s+)?([A-Za-z_]\w*)\s*(?:\[[^\]]*\])?\s*;')


_LINES = {}


def develop_repro_check(plan, repo):
    """(0-1) plan.develop_repro 판정(H-169) — [(키, 메시지)]. 키 'develop-repro' 는 실패, 'develop-repro-note' 는 참고.
    CBRD-28028(11-11): 캐시된 설치본(develop + 다른 작업 커밋)으로 스윕하고 diff 만 보고 plan 으로 가려 했다 — S0 의 '최신 develop 을 새로
    빌드해 재현' 을 plan 이 증거로 들고 오게 한다. rev 는 upstream/develop 의 커밋이면서 이 브랜치의 조상, 설치본 BUILD_REV 첫 줄 rev 가 같아야 한다."""
    dr = plan.get('develop_repro')
    if not dr:
        return [('develop-repro', 'plan.develop_repro 가 없다 — S0: 브랜치의 merge-base(upstream/develop)를 새로 빌드한 설치본에서 재현한 '
                                  'rev·install·result·artifact 를 적는다(재현할 증상이 없는 작업이면 result=not-applicable 과 note)')]
    out, result = [], dr.get('result')
    if result == 'not-reproduced':
        out.append(('develop-repro', 'develop_repro.result=not-reproduced — 최신 develop 에서 재현되지 않으면 plan 으로 가지 않는다(S0) — 사용자에게 보고'))
    if result == 'not-applicable':
        if not str(dr.get('note', '')).strip():
            out.append(('develop-repro', 'develop_repro.result=not-applicable 이면 note 에 이유(기능 추가·성능 작업 등)를 적는다'))
        return out
    if not str(dr.get('artifact', '')).strip():
        out.append(('develop-repro', 'develop_repro.artifact(재현 스크립트·출력 경로)가 비었다'))
    rev = str(dr.get('rev', '')).strip()
    full = sh('git', '-C', repo, 'rev-parse', '--verify', '-q', rev + '^{commit}').stdout.strip() if rev else ''
    if not full:
        out.append(('develop-repro', 'develop_repro.rev `%s` 를 리포에서 찾지 못했다 — upstream/develop 의 rev(9자 이상)를 적는다' % rev))
        return out
    if sh('git', '-C', repo, 'merge-base', '--is-ancestor', full, 'upstream/develop').returncode:
        out.append(('develop-repro', 'develop_repro.rev %s 는 upstream/develop 의 커밋이 아니다 — 작업 커밋이 섞인 빌드로 재현했다(H-169)' % rev))
    if sh('git', '-C', repo, 'merge-base', '--is-ancestor', full, 'HEAD').returncode:
        out.append(('develop-repro', 'develop_repro.rev %s 가 이 브랜치(HEAD)의 조상이 아니다 — 재현한 develop 에서 브랜치를 만든다' % rev))
    mb = sh('git', '-C', repo, 'merge-base', 'HEAD', 'upstream/develop').stdout.strip()
    if mb and full != mb:
        out.append(('develop-repro-note', 'develop_repro.rev %s ≠ 지금 merge-base %s — 브랜치가 그 뒤 develop 을 받았다(재현은 그 전 기준)' % (rev, mb[:9])))
    inst = os.path.expanduser(str(dr.get('install', '')))
    br = os.path.join(inst, 'BUILD_REV')
    if os.path.isfile(br):
        with open(br, encoding='utf-8', errors='replace') as fp:
            first = fp.readline().strip()
        m = _re.search(r'\b([0-9a-f]{7,40})\b', first.replace('rev=', ' '))
        if not m or not full.startswith(m.group(1)):
            out.append(('develop-repro', '설치본 %s 의 BUILD_REV 첫 줄 `%s` 이 develop_repro.rev %s 와 다르다 — 그 rev 를 새로 빌드한 설치본으로 재현한다'
                        % (inst, first[:60], rev)))
    else:
        out.append(('develop-repro-note', '설치본 %s 에 BUILD_REV 가 없다(지웠거나 경로가 틀림) — 빌드 rev 대조를 건너뜀' % (inst or '(빈 경로)')))
    return out


def cause_functions(plan):
    """plan 이 원인 자리로 적은 함수 이름들 — root_cause.cause.site('file:function' 또는 'file:line' 이면 함수 없음)와 role=root-fix 인 changes."""
    out = []
    site = str(((plan.get('root_cause') or {}).get('cause') or {}).get('site', ''))
    tail = site.rsplit(':', 1)[-1].strip() if ':' in site else site.strip()
    if tail and not tail.isdigit():
        out.append(tail.rstrip('()').strip())
    out += [t for c in plan.get('changes', []) if c.get('role') == 'root-fix'
            for t in _re.findall(r'[A-Za-z_][A-Za-z0-9_]*', c.get('function', '')) if len(t) > 2]
    return out


def numeric_switch_check(plan, diff_text, fn_of):
    """(7) NUMERIC 경로 전환(H-180, 자가진화 #118) — (스위치 목록, [(키, 메시지)]). performance 악영향 항목이 없으면 실패."""
    from .static_lint import numeric_switches
    sw = numeric_switches(diff_text, fn_of)
    msgs = [('numeric-switch-note', '⚠ NUMERIC 경로 전환 — %s:%d %s: 지움 %s → 더함 %s — develop 대비 측정·사용자 보고(규칙 #118)'
             % (s['file'], s['line'], s['function'] or '', s['double'], s['numeric'])) for s in sw]
    if sw and not any(e.get('aspect') == 'performance' for e in (plan.get('adverse_effects') or [])):
        msgs.append(('numeric-switch', 'NUMERIC 경로 전환이 있는데 plan.adverse_effects 에 performance 항목이 없다 — develop 대비 측정 계획·결과를 적고 '
                                       '승인 요청에 `성능 변화 확인:` 을 단다(규칙 #118, 사용자 지시 2026-11-12)'))
    return sw, msgs


def _lines(repo, file):
    key = os.path.join(repo, file)
    if key not in _LINES:
        try:
            with open(key, encoding='utf-8', errors='replace') as fp:
                _LINES[key] = fp.read().split('\n')
        except OSError:
            _LINES[key] = []
    return _LINES[key]


def _struct_aliases(repo, file, sname, end_line):
    """구조체 태그 + typedef 이름(`} NAME;`·`typedef struct tag NAME;`) — 함수의 타입 참조(fn_types)와 맞춰 볼 이름들."""
    names = {sname}
    lines = _lines(repo, file)
    if not lines:
        return names
    m = _re.match(r'\s*}\s*([A-Za-z_]\w*)\s*;', lines[end_line - 1]) if 0 < end_line <= len(lines) else None
    if m:
        names.add(m.group(1))
    for ln in lines:
        m = _re.match(r'\s*typedef\s+(?:struct|class)\s+' + _re.escape(sname) + r'\s+([A-Za-z_]\w*)\s*;', ln)
        if m:
            names.add(m.group(1))
    return names


def release_check(plan, repo, g, added):
    """반환 (실패 메시지들, 참고 메시지들, 해제 경로 후보 fid 들). added = {file: [(new_line, text)]}(static_lint._added).
    상태 찾기: diff 가 구조체 본문 안에 더한 원시 포인터 필드 + plan.lifetime_state('구조체.필드'). 없으면 검사하지 않는다."""
    states = []                                      # (구조체 이름, 필드, 파일, 구조체 끝 줄)
    for f, rows in added.items():
        sts = g.db.execute('SELECT name, start_line, end_line FROM structs WHERE file=?', (f,)).fetchall()
        for n, t in rows:
            m = PTR_MEMBER.match(t)
            inside = [x for x in sts if x[1] < n < x[2]]
            if m and inside:
                sname, _, end = min(inside, key=lambda x: x[2] - x[1])
                states.append((sname, m.group(1), f, end))
    for d in plan.get('lifetime_state') or []:
        sname, _, field = d.partition('.')
        for name, f, a, b in g.db.execute('SELECT name, file, start_line, end_line FROM structs WHERE name=?', (sname,)).fetchall()[:1]:
            states.append((name, field, f, b))
        if not g.db.execute('SELECT 1 FROM structs WHERE name=?', (sname,)).fetchone():
            states.append((sname, field, '', 0))      # 그래프 범위 밖 구조체 — 필드 이름으로만 찾는다
    if not states:
        return [], [], []
    _LINES.clear()                                   # 게이트 한 번 = 작업 트리 한 상태
    sites = plan.get('release_sites') or []
    fails, notes = [], []
    desc = ', '.join(sorted({'%s.%s' % (s, fld) for s, fld, _, _ in states}))
    if not sites:
        fails.append('수명 있는 상태(%s)를 더했는데 plan.release_sites 가 비었다 — 그 상태를 놓는 자리(free·decache·retire·clear·destroy 호출부)를 '
                     '전수로 적고 각각 released(여기서 놓는다)·cannot-attach(이 경로엔 붙을 수 없다)·not-applicable 로 판정한다(META-REVIEW PR#7658, H-33)' % desc)
    cands = {}
    for sname, field, f, end in states:
        aliases = _struct_aliases(repo, f, sname, end) if f else {sname}
        pat = _re.compile(r'(->|\.)\s*' + _re.escape(field) + r'\b')
        for fid, name, file, a, b in g.db.execute('SELECT fid, name, file, start_line, end_line FROM functions ORDER BY fid'):
            if not RELEASE_NAME.search(name.split('::')[-1]):
                continue
            uses_type = bool(set(g.types(fid)) & aliases)
            body = '\n'.join(_lines(repo, file)[a - 1:b])
            touches = bool(pat.search(body))
            if uses_type or touches:
                prev = cands.get(fid, (name, False))
                cands[fid] = (name, prev[1] or touches)
    for fid, (name, touches) in sorted(cands.items()):
        short = name.split('::')[-1]
        if not any(short in str(s.get('site', '')) for s in sites):
            fails.append('해제 경로 후보 %s 에 release_sites 판정이 없다 — %s' % (fid, '새 필드를 이미 다룬다(놓는가 확인)' if touches
                                                                           else '이 구조체를 다루는데 새 필드는 안 다룬다(여기서 새는가?)'))
    for s in sites:
        if s.get('verdict') == 'released' and not s.get('why'):
            notes.append('release_sites %s: released 인데 why(어느 줄에서 놓나) 가 비었다' % s.get('site'))
    if cands:
        notes.append('해제 경로 후보 %d개(변경 파일과 같은 디렉터리 범위 — 그 밖의 놓는 자리는 plan 에 직접 적는다): %s'
                     % (len(cands), ', '.join(sorted(n for n, _ in cands.values()))[:400]))
    return fails, notes, sorted(cands)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--plan', required=True); ap.add_argument('--repo', default=os.path.expanduser('~/dev/sources/cubrid'))
    ap.add_argument('--commits', default='', help='<base>..<head>: 커밋마다 홀로 컴파일되는지도 본다(compile_check) — 나눈 커밋 필수')
    ap.add_argument('--base', default='HEAD', help='비교 기준 rev (기본 HEAD: 미커밋 변경을 본다; 커밋했으면 upstream/develop 등)')
    ap.add_argument('--before', default='', help='plan 시점 codegraph.sqlite3 (기본: plan 과 같은 디렉터리)')
    a = ap.parse_args()
    plan = json.load(open(a.plan, encoding='utf-8')); out = os.path.dirname(os.path.abspath(a.plan))
    repo = a.repo; res = {'ok': True, 'checks': {}}
    def fail(k, msg): res['ok'] = False; res['checks'].setdefault(k, []).append(msg)
    # (0) 악영향 검토 — 사용자 지시 2026-11-11(CBRD-28019: 접기를 막자 빈 갈래가 표를 끝까지 읽었는데 승인 표에 없었다).
    #     plan 은 바꾸는 경로마다 정확성·성능·호환의 해를 적고(S2), blocking 이 남아 있으면 구현으로 가지 않는다.
    effects = plan.get('adverse_effects') or []
    if not effects:
        fail('adverse', 'plan.adverse_effects 가 없다 — S2 악영향 검토(정확성·성능·호환, 전→후·근거)를 채워 승인 표에 보인다')
    for e in effects:
        if not str(e.get('evidence', '')).strip():
            fail('adverse', f"adverse_effects[{e.get('aspect')}/{e.get('where', '')[:40]}]: evidence 가 비었다 — 잰 값이나 file:line, 못 쟀으면 미측정과 이유")
        if e.get('verdict') == 'blocking':
            fail('adverse', f"adverse_effects[{e.get('aspect')}/{e.get('where', '')[:40]}]: blocking — plan 을 고쳐 다시 승인받는다")
    # (0-1) 최신 develop 재현 — H-169
    for k, m in develop_repro_check(plan, repo):
        if k == 'develop-repro':
            fail(k, m)
        else:
            res['checks'].setdefault(k, []).append(m)
    if effects and not any(e.get('aspect') == 'performance' for e in effects):
        res['checks'].setdefault('adverse-note', []).append('adverse_effects 에 performance 항목이 없다 — 더하거나 없애는 일(스캔·정렬·물질화·재컴파일·왕복)이 없다는 근거를 한 항목으로 적는다')

    # (1) 범위
    diff = sh('git', '-C', repo, 'diff', '--name-only', a.base).stdout.split() + sh('git', '-C', repo, 'ls-files', '--others', '--exclude-standard', 'src').stdout.split()
    changed_files = sorted({f for f in diff if f.endswith(('.c', '.cpp', '.h', '.hpp', '.cc'))})
    plan_files = {c['file'] for c in plan.get('changes', [])}
    # plan 의 function 칸은 사람이 "a / b / c" 나 "(선언 3곳: a, b)" 처럼 여러 이름을 적기도 한다 — 식별자 토큰 전부를 인정한다 (2026-09-30)
    import re as _re
    plan_fns = set()
    for c in plan.get('changes', []):
        toks = [t for t in _re.findall(r'[A-Za-z_][A-Za-z0-9_]*', c['function']) if len(t) > 2]; prev = None
        for t in toks:
            if t.startswith('_') and prev:   # "heap_attr_readval_int / _bigint / _short" 식 축약: 앞 이름의 마지막 조각을 바꾼다
                t = prev.rsplit('_', 1)[0] + t
            plan_fns.add((c['file'], t)); prev = t
    plan_wild = {c['file'] for c in plan.get('changes', []) if '*' in c['function']}   # "file: *" 는 그 파일 전체 허용
    for f in changed_files:
        if f not in plan_files: fail('scope', f'plan 밖 파일 변경: {f}')
    for f in plan_files:
        if f not in changed_files: res['checks'].setdefault('scope-note', []).append(f'plan 에 있으나 변경 없음: {f}')
    diff_text = sh('git', '-C', repo, 'diff', '-U0', a.base, '--', *changed_files).stdout if changed_files else ''
    changed_lines = CP.parse_unified_diff(diff_text)
    # (2) codestyle — 원본을 복사해 스크립트를 돌리고 diff
    cs = os.path.join(repo, '.github', 'workflows', 'codestyle.sh')
    if os.path.isfile(cs):
        for f in changed_files:
            tmp = tempfile.mkdtemp(); dst = os.path.join(tmp, os.path.basename(f)); shutil.copy(os.path.join(repo, f), dst)
            sh('bash', cs, dst); d = sh('diff', '-q', os.path.join(repo, f), dst)
            if d.returncode: fail('codestyle', f'{f}: codestyle.sh 가 바꾼 줄 있음 → 스크립트 출력으로 교체')
            shutil.rmtree(tmp, ignore_errors=True)
    # (2-1) case fall through 를 주석으로만 표시하지 않는다 — 주석을 지우고 컴파일하는 Jenkins 이미지(ccache 3.1.x)에서
    #       -Werror=implicit-fallthrough 로 Release 빌드가 깨진다(CUBRIDQA-1703, PR#8388). 추가한 줄만 본다.
    from .static_lint import _added as _ft_added, fallthrough_comment_lines
    for f, rows in _ft_added(diff_text).items():
        path = os.path.join(repo, f)
        if not os.path.isfile(path):
            continue
        for ln, t, only_assert in fallthrough_comment_lines(open(path, encoding='utf-8', errors='replace').read().split('\n'),
                                                            sorted({r[0] for r in rows})):
            fail('fallthrough', f'{f}:{ln}: case fall through 를 주석({t[:50]})으로만 표시 — `[[fallthrough]];` 로'
                 + (' (앞 문장이 assert 뿐: release 는 무해, debug 빌드만 위험)' if only_assert else ''))
    # (2-2) 앞 상태를 er_errid () 로 재고 er_clear () 를 고르는 분기 — 경고 뒤의 오류를 못 지운다(자가진화 #120 → H-181). 참고(실패 아님)
    from .static_lint import errid_gap_hits
    for f, rows in _ft_added(diff_text).items():
        for h in errid_gap_hits(repo, f, {r[0] for r in rows}):
            res['checks'].setdefault('errid-note', []).append('%s:%d %s: `%s = er_errid ()` 로 잰 앞 상태로 er_clear () 를 고른다 — 앞서 남은 경고 뒤의 오류를 '
                                                             '못 지운다, er_errid_if_has_error () 로(규칙 #120)' % (h.file, h.line, h.fn, h.facts['var']))
    # (3) -fsyntax-only
    sc = AD.self_check_build(repo, [f for f in changed_files if f.endswith(('.c', '.cpp', '.cc'))])
    res['checks']['syntax'] = sc
    if sc.get('ran') and any(v not in ('ok', 'no-compile-command', 'no-ninja-target') for v in sc['results'].values()): fail('syntax-fail', '컴파일 실패 — checks.syntax.results 참조')   # 'syntax' 는 결과 dict 자리라 다른 키로 (2026-10-16 AttributeError)
    res['skipped'] = [] if sc.get('ran') else ['syntax: ' + sc.get('reason', '')]
    if a.commits:
        # 커밋 단위 컴파일: 헝크로 나눈 커밋이 홀로 컴파일되지 않던 사고(2026-09-30) — 게이트가 직접 돈다
        cc = subprocess.run([sys.executable, '-m', 'tools.harness.compile_check', '--repo', repo, '--commits', a.commits], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, universal_newlines=True, cwd=ROOT)
        res['checks']['commits'] = [l for l in cc.stdout.splitlines() if l.strip()]
        if cc.returncode: fail('commits', f'커밋 단위 컴파일 실패 ({a.commits}) — checks.commits 참조')
    if sc.get('ran'): res['skipped'] += [f'syntax({f}): {v}' for f, v in sc['results'].items() if v in ('no-compile-command', 'no-ninja-target')]
    # (4) 관문 짝 전후 비교
    before_db = a.before or os.path.join(out, 'codegraph.sqlite3')
    scope = set(changed_files)
    for f in changed_files:
        d = os.path.dirname(f); dd = os.path.join(repo, d)
        if os.path.isdir(dd): scope |= {os.path.join(d, fn) for fn in os.listdir(dd) if fn.endswith(('.c', '.cpp', '.h', '.hpp'))}
    g_after = CG.CodeGraph.build(repo, sorted(scope), os.path.join(out, 'codegraph.after.sqlite3'), log=lambda m: None) if changed_files else None
    g_before = CG.CodeGraph(before_db) if os.path.isfile(before_db) else None
    touched = []
    if g_after:
        for f, lns in changed_lines.items():
            for fn in g_after.functions_in(f, lns):
                touched.append(fn.fid)
                if not in_plan_scope(fn.file, fn.name, plan_fns) and fn.file not in plan_wild: fail('scope', f'plan 밖 함수 변경: {fn.fid}')
                pa = R.latch_pairing(g_after, fn.fid); pb = R.latch_pairing(g_before, fn.fid) if g_before and g_before.function(fn.fid) else {}
                delta = {k: pa.get(k, 0) - pb.get(k, 0) for k in set(pa) | set(pb) if pa.get(k, 0) != pb.get(k, 0)}
                unbalanced = {k: v for k, v in pa.items() if v}
                if unbalanced:
                    declared = next((c.get('gate_contract', '') for c in plan.get('changes', []) if c['file'] == fn.file and fn.name in c['function']), '')
                    if declared: res['checks'].setdefault('gates-declared', []).append(f'{fn.fid}: {unbalanced} — 계약: {declared[:120]}')
                    elif delta and g_before is not None and g_before.function(fn.fid): fail('gates', f'{fn.fid}: 이 변경이 관문 카운트를 바꿈 {delta} (현재 불균형 {unbalanced}) 인데 plan.gate_contract 가 비어 있음')
                    else: res['checks'].setdefault('gates-note', []).append(f'{fn.fid}: 불균형 {unbalanced} 은 변경 전에도 같음(또는 before 그래프 없음) — 빌더의 소유권 이전이면 정상, 아니면 선재 결함 후보')
    # (5) 구조 먼저 — 성능 작업이면 structure.json (harness/구조우선-성능작업.md)
    perf_like = any(c.get('rule_ids') for c in plan.get('changes', []))
    if plan.get('perf') or perf_like:
        from . import structure_check as SC
        sp = plan.get('structure') or os.path.join(out, 'structure.json')
        errs, notes = SC.check(os.path.expanduser(sp), 'gate')
        for e in errs: fail('structure', e)
        for n in notes: res['checks'].setdefault('structure-note', []).append(n)
        if perf_like and not plan.get('perf'): res['checks'].setdefault('structure-note', []).append('changes 에 성능 rule_ids 가 있어 성능 작업으로 보고 검사했다 — plan.perf=true 로 적는다')
    # (5-1) 성능 변형의 동치 증명 — 사용자 지시 2026-11-20(perf → LLM 변형 → CBMC 동치 검증, 성능 변형일 때만 필수).
    #       rule_ids 가 붙은 변경은 variant.equiv(증명 케이스, proof.json SUCCESSFUL·지금 본문과 같음) 이나 variant_exempt(대상이 아닌 이유)
    sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'equiv'))
    import cbmc_equiv
    for c in plan.get('changes', []):
        if not c.get('rule_ids'):
            continue
        v = c.get('variant') or {}
        if v.get('equiv'):
            cp = v['equiv'] if os.path.isabs(os.path.expanduser(v['equiv'])) else os.path.join(out, v['equiv'])
            okq, qmsgs = cbmc_equiv.check(os.path.expanduser(cp), repo)
            for m in qmsgs:
                fail('equiv', f"{c.get('file')}:{c.get('function')}: {m}")
        elif not str(c.get('variant_exempt', '')).strip():
            fail('equiv', f"{c.get('file')}:{c.get('function')}: 성능 변경(rule_ids)인데 variant.equiv(CBMC 동치 증명 케이스)도 variant_exempt(증명 대상이 아닌 이유)도 없다 — harness/동치검증-성능변형.md")
    # (6) 수명 있는 상태 — 해제 경로 전수 (META-REVIEW PR#7658 → H-33)
    if g_after is not None:
        from .static_lint import _added
        rf, rn, rc = release_check(plan, repo, g_after, _added(diff_text))
        for m in rf: fail('lifetime', m)
        for m in rn: res['checks'].setdefault('lifetime-note', []).append(m)
        if rc: res['lifetime_candidates'] = rc
    # (7) NUMERIC 경로 전환 — 같은 함수에서 DOUBLE 경로를 지우고 NUMERIC 경로를 더했으면 performance 악영향 항목이 있어야 한다(H-180)
    def _fn_of(f, line):
        fs = g_after.functions_in(f, [line]) if g_after is not None else []
        return fs[0].name if fs else None
    sw, msgs = numeric_switch_check(plan, diff_text, _fn_of)
    if sw:
        res['numeric_switch'] = sw
    for k, m in msgs:
        if k == 'numeric-switch':
            fail(k, m)
        else:
            res['checks'].setdefault(k, []).append(m)
    # (10) 근본 원인 우선 — harness/근본원인-우선.md, 검사 ⑩-1~4·6~8 은 root_cause.plan_issues. 사용자 결정 Q1(2026-12-16 "첫 달은 참고로 두자"):
    #      GRACE_UNTIL 까지는 root-cause-note(참고), 다음 날부터 실패 — 2026-12-30 유예 종료.
    from . import root_cause as RCM
    rc_issues, rc_notes = RCM.plan_issues(plan, g_after, repo, lambda f, a_, b_: '\n'.join(_lines(repo, f)[a_ - 1:b_]))
    for m in rc_issues:
        if RCM.enforced():
            fail('root-cause', m)
        else:
            res['checks'].setdefault('root-cause-note', []).append(RCM.grace_note() + ': ' + m)
    for m in rc_notes:
        res['checks'].setdefault('root-cause-note', []).append(m)
    # (10-5) 참고: 덧붙이기 신호 + GCC 경고 강화 diff(반성-및-제안 §2.2 ⑩-5·§4.2 우선 1, 사용자 승인 2026-12-16). 실패로 쓰지 않는다 —
    #       표시가 있으면 판정 줄에 ⁺ 를 붙여 승인 표에서 보이게 한다. 원인 함수(root_cause.cause.site·role=root-fix)는 표시하지 않는다.
    from . import additive_signal as AS, gcc_warn as GW
    rows = AS.count(diff_text, _fn_of)
    causes = cause_functions(plan)
    flags = AS.flagged(rows, causes)
    if rows:
        res['additive_signal'] = rows
    for r in flags:
        res['checks'].setdefault('additive-note', []).append(AS.note(r, bool(causes)))
    res['additive_flag'] = bool(flags)
    # (11) 동시성 신호 — lock-free·원자 연산 변경은 사람 리뷰가 필수다(plan.questions 에 묻는 항목이 없으면 실패), 더해진 sleep 은 참고
    csig = AS.concurrency_signals(diff_text)
    for m in AS.concurrency_notes(csig):
        res['checks'].setdefault('concurrency-note', []).append(m)
    lf_issue = AS.lockfree_gate_issue(csig, plan)
    if lf_issue:
        fail('lockfree-review', lf_issue)
    if g_after is not None and changed_files:
        ranges = {}
        for f, lns in changed_lines.items():
            for fn in g_after.functions_in(f, lns):
                ranges.setdefault(fn.file, []).append((fn.start_line, fn.end_line, fn.name))
        gw = GW.new_warnings(repo, a.base, changed_files, ranges)
        res['gcc_warn'] = gw
        for m in GW.notes(gw):
            res['checks'].setdefault('warn-note', []).append(m)
    res['changed_files'] = changed_files; res['touched_functions'] = touched
    json.dump(res, open(os.path.join(out, 'gate.json'), 'w'), ensure_ascii=False, indent=1)
    verdict = 'GATE FAIL' if not res['ok'] else ('GATE OK' if not res.get('skipped') else 'GATE OK* (건너뛴 검사 있음 — 컴파일을 확인한 것이 아니다)')
    if res.get('additive_flag'):
        verdict = verdict.replace('GATE OK', 'GATE OK⁺', 1).replace('GATE FAIL', 'GATE FAIL⁺', 1) + ' ⁺ 원인 자리가 아닌(또는 모르는) 함수에 조건이 늘었다(additive-note) — 승인 표에 싣는다'
    print(verdict + f' — files {len(changed_files)}, functions {len(touched)}')
    for m in res.get('skipped', []): print(f'  skipped: {m}')
    for k, v in res['checks'].items():
        if k == 'syntax': print(f'  syntax: {"ran" if v.get("ran") else "skipped: " + v.get("reason","")}' + (f' {v["results"]}' if v.get('ran') else '')); continue
        for m in v: print(f'  {k}: {m}')
    sys.exit(0 if res['ok'] else 1)

if __name__ == '__main__': main()
