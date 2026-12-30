"""근본 원인 우선 — plan 의 root_cause(게이트 ⑩)와 finding 의 원인 칸(판정기)을 한 곳에서 본다. 정본 `harness/근본원인-우선.md`.

사용자 지시 2026-12-16 "코드를 짜거나 패치할때 덧붙이지 말고 근본적 문제를 지적해 줬으면 좋겠음", 승인(§7 1~9 "이건 전부 승인한다").
사용자 결정 2026-12-16 Q1 "첫 달은 참고로 두자" → GRACE_UNTIL 까지는 참고 출력, 그 다음 날부터 실패(게이트)·requery(판정기).
사용자 결정 2026-12-30: 유예를 끝냈다(GRACE_UNTIL = 2026-12-29) — 지금은 실패·requery.
               Q2 "설계 판정으로 게시해" → finding.additive_patch 는 `[설계 판정]` 으로 게시(comment_header 가 원인 자리 → 고친 자리를 붙인다).

  plan ⑩   ⑩-1 결함 재현(develop_repro=reproduced)인데 root_cause 가 없거나 not_applicable
           ⑩-2 fix_site=cause 인데 원인 함수가 changes(role=root-fix)에 없음
           ⑩-3 fix_site=symptom|both 인데 fix_site_why 가 40자 미만이거나 questions 에 원인·증상 자리 결정이 없음
           ⑩-4 changes 의 role 이 모두 symptom-guard·defense
           ⑩-6 pattern_sites — pattern_symbols(꼴을 만드는 함수·필드)가 있으면 그 호출자·사용자(코드 그래프 범위) 하나하나에 판정,
               없으면 pattern_sites 가 하나 이상
           ⑩-7 how_confirmed=static 뿐인데 tests 에 kind=root-only(원인만 고친 빌드로 재현이 사라짐)가 없음 — 늘 참고(#183)
           ⑩-8 결함 재현인데 alternatives 에 kind=structural|removal 이 없음(실험 #171: 구조안 칸이 없으면 나오지 않았다)
           ⑩-9 결함 재현인데 root_cause.introduced_by(결함 꼴을 들여온 커밋)가 없음, 또는 prior_fix=true(그 커밋이 같은 증상을 막으려던 수정)인데
               채택한 대안이 structural·removal 이 아니고 questions 에 그 결정이 없음(2026-12-30 PR#9629)
           (⑩-5 덧붙이기 신호는 additive_signal.py — 늘 참고)
  finding  category=버그 가능성·설계 판정이면 fix_level, 버그 가능성이고 중요도 높음·중간이면 root_cause·pattern_sites,
           fix_level=symptom 이면 why_not_root. additive_patch 는 {patched_site, cause_site, evidence} 가 있어야 하고 [설계 판정] 으로.
           cert_risk 는 우선순위·등급을 계산하고 중요도와 크게 어긋나면(L1·🟢, L3·🔴) needs_judgment.
"""
import datetime
import re
from typing import Dict, Iterable, List, Optional, Tuple

GRACE_UNTIL = datetime.date(2026, 12, 29)     # 유예 끝 — 사용자 결정 2026-12-30("지금 하네스 수정안 진행 하렴": PR#9629 의 증상 자리 덧붙이기 뒤). 처음 값은 2027-01-16(Q1, 2026-12-16)
ROLES = ('root-fix', 'pattern-fix', 'defense', 'symptom-guard', 'cleanup', 'test-hook')
AUTO_ID = r'^(?:LINT|ORBUF|OR-BUF|MEAS|AUTO)[-_]'   # 도구가 낸 findings.auto.json 의 id 접두
MIN_WHY = 40                                  # fix_site_why 하한 — 한 문장으로 '왜 원인 자리를 안 고치나' 를 쓰는 길이(초안 §2.2 ⑩-3)


def enforced(today: Optional[datetime.date] = None) -> bool:
    return (today or datetime.date.today()) > GRACE_UNTIL


def grace_note() -> str:
    return f'참고({GRACE_UNTIL.isoformat()} 까지 — 그 다음 날부터 실패, 사용자 결정 Q1)'


def _fn_name(site: str) -> str:
    """'file:function' · 'file:function ()' · 'file:function (STEP 2, …)' → 함수 이름. 'file:123' 이면 ''."""
    s = str(site or '')
    tail = s.split(':', 1)[1] if ':' in s else s
    m = re.match(r'\s*([A-Za-z_]\w*(?:::\w+)*)', tail)
    return m.group(1) if m and not tail.strip()[:1].isdigit() else ''


def _is_defect(plan: Dict) -> bool:
    return (plan.get('develop_repro') or {}).get('result') == 'reproduced'


def plan_issues(plan: Dict, g=None, repo: str = '', read_body=None) -> Tuple[List[str], List[str]]:
    """(issues, notes). issues 는 GRACE_UNTIL 이 지나면 게이트 실패, 그 전엔 참고. notes 는 늘 참고.
    g: 코드 그래프(⑩-6 후보 — 없으면 후보 검사를 건너뛴다). read_body(file, a, b) → 함수 본문(필드 사용자 찾기용)."""
    issues, notes = [], []
    rc = plan.get('root_cause') or {}
    changes = plan.get('changes') or []
    if not _is_defect(plan):
        return issues, notes                     # 기능·성능 작업 — 원인 사슬이 없다
    if not rc or rc.get('not_applicable'):
        issues.append('⑩-1 결함 재현(develop_repro=reproduced)인데 root_cause 가 없다 — 증상 → 원인 사슬, 고치는 자리, 같은 꼴 다른 자리를 적는다'
                      '(harness/근본원인-우선.md)' + (f" — not_applicable: {rc.get('not_applicable')}" if rc else ''))
    else:
        cause_fn = _fn_name((rc.get('cause') or {}).get('site', ''))
        fix_site = rc.get('fix_site')
        root_fns = {t for c in changes if c.get('role') == 'root-fix' for t in re.findall(r'[A-Za-z_]\w*', c.get('function', ''))}
        if fix_site == 'cause' and cause_fn and cause_fn not in root_fns:
            issues.append(f'⑩-2 fix_site=cause 인데 원인 함수 {cause_fn} 가 changes(role=root-fix)에 없다')
        if fix_site in ('symptom', 'both'):
            why = str(rc.get('fix_site_why', '')).strip()
            asked = any(re.search(r'원인|증상|root|symptom', str(q)) for q in plan.get('questions') or [])
            if len(why) < MIN_WHY or not asked:
                issues.append(f'⑩-3 fix_site={fix_site} — 원인 자리를 고치지 않는 이유(fix_site_why ≥ {MIN_WHY}자)와 그 결정을 묻는 질문(questions)이 '
                              '있어야 한다 — 사용자 승인 대상')
        sites = rc.get('pattern_sites')
        syms = [s for s in rc.get('pattern_symbols') or [] if s]
        if not sites:
            issues.append('⑩-6 pattern_sites 가 비었다 — 결함 꼴의 이름(pattern)과 같은 꼴을 만드는 생산자·소비자를 찾아 자리마다 '
                          'fixed-here·not-affected·separate 로 판정한다')
        elif g is not None and syms:
            missing = [c for c in pattern_candidates(g, syms, read_body)
                       if not any(c.split(':')[-1] in str(s.get('site', '')) for s in sites if isinstance(s, dict))]
            if missing:
                issues.append('⑩-6 pattern_symbols %s 의 호출자·사용자 중 pattern_sites 에 판정이 없는 것: %s'
                              % (', '.join(syms), ', '.join(missing[:12]) + (' …' if len(missing) > 12 else '')))
        intro = rc.get('introduced_by')
        if not intro:
            issues.append('⑩-9 root_cause.introduced_by 가 없다 — 결함 꼴을 들여온 커밋을 `git log -S`·blame 으로 찾아 적는다(못 찾으면 "unknown: <찾은 방법>"). '
                          '그 커밋이 같은 증상을 막으려던 수정이면 prior_fix=true')
        elif isinstance(intro, dict) and intro.get('prior_fix'):
            chosen = {a.get('kind') for a in plan.get('alternatives') or [] if a.get('chosen')}
            asked = any(re.search(r'구조|structural|덧붙|앞 수정|prior', str(q)) for q in plan.get('questions') or [])
            if not chosen & {'structural', 'removal'} and not asked:
                issues.append('⑩-9 introduced_by.prior_fix=true — 앞 수정(%s)이 같은 증상을 막으려던 것이다. 그 분기에 조건을 더하는 안 대신 구조안을 '
                              '채택하거나, 국소안을 고르는 이유를 questions 로 사용자에게 묻는다' % intro.get('commit', '?'))
        conf = (rc.get('cause') or {}).get('how_confirmed')
        if conf == 'static' and not any(t.get('kind') == 'root-only' for t in plan.get('tests') or []):
            notes.append('⑩-7 원인을 정적으로만 확정했다 — "원인만 고친 빌드로 재현이 사라짐" 시험(tests kind=root-only)을 권한다(#183)')
    roles = [c.get('role') for c in changes]
    if changes and all(r in ('symptom-guard', 'defense') for r in roles):
        issues.append('⑩-4 changes 가 모두 symptom-guard·defense 다 — 원인 자리 수정(root-fix)이 없다')
    if changes and not all(r for r in roles):
        notes.append('changes[].role 이 빈 항목이 있다(root-fix·pattern-fix·defense·symptom-guard·cleanup·test-hook)')
    kinds = {a.get('kind') for a in plan.get('alternatives') or []}
    if not kinds & {'structural', 'removal'}:
        issues.append('⑩-8 결함 수정인데 alternatives 에 kind=structural(구조안)·removal(메커니즘을 없애는 안)이 없다 — 채택은 자유, 기각 이유는 필수'
                      '(실험 #171)')
    return issues, notes


def pattern_candidates(g, symbols: Iterable[str], read_body=None) -> List[str]:
    """pattern_symbols 의 호출자(함수 이름이면)와 사용자(필드 이름 — 그래프 범위의 함수 본문에서 `->x`·`.x`) — fid 목록."""
    out = set()
    fields = []
    for s in symbols:
        rows = g.db.execute('SELECT fid FROM functions WHERE name=?', (s,)).fetchall()
        if rows:
            for (fid,) in rows:
                out.update(g.callers(fid))
        else:
            fields.append(s)
    if fields and read_body:
        pat = re.compile(r'(->|\.)\s*(?:%s)\b' % '|'.join(re.escape(f) for f in fields))
        for fid, file, a, b in g.db.execute('SELECT fid, file, start_line, end_line FROM functions'):
            if pat.search(read_body(file, a, b) or ''):
                out.add(fid)
    return sorted(out)


# ---- finding ----

def cert_priority(r: Dict) -> Dict:
    """cert_risk {severity 1~3, likelihood 1~3, detectable bool, repairable bool} → priority·level.
    SEI 수선 비용 = 1 + 탐지 가능 + 수선 가능(2026-12-16 위험 평가 표: EXP34-C 3·3·No/Yes = P18, ERR33-C Yes/Yes = P27, MEM30-C No/No = P9).
    L1 = P12~27, L2 = P6~9, L3 = P1~4. 사람이 priority·level 을 적었으면 그대로 둔다."""
    r = dict(r or {})
    try:
        if 'priority' not in r:
            rem = r.get('remediation') or (1 + bool(r.get('detectable')) + bool(r.get('repairable')))
            r['priority'] = int(r['severity']) * int(r['likelihood']) * int(rem)
        if 'level' not in r:
            p = int(r['priority'])
            r['level'] = 'L1' if p >= 12 else 'L2' if p >= 6 else 'L3'
    except (KeyError, TypeError, ValueError):
        pass
    return r


def finding_check(f: Dict, today: Optional[datetime.date] = None) -> Tuple[List[str], List[str]]:
    """(blocking 이유, 참고 이유). blocking 이유가 있으면 판정기가 valid 로 두지 않는다(GRACE_UNTIL 전에는 참고로 내린다).
    f 를 고친다: additive_patch → category '설계 판정', cert_risk → priority·level."""
    block, note = [], []
    if f.get('auto') or re.match(AUTO_ID, str(f.get('id', ''))):
        return [], []                            # 결정론 도구가 낸 지적(LINT·OR-BUF·MEAS) — 원인 칸은 도구가 채울 수 없다
    cat = f.get('category')
    imp = f.get('importance') or ('높음' if f.get('severity') == 'blocking' else '중간' if f.get('severity') == 'non-blocking' else '')
    if cat in ('버그 가능성', '설계 판정') and f.get('fix_level') not in ('root', 'symptom', 'n/a'):
        block.append('fix_level(root·symptom·n/a — 제안이 고치는 층위)이 없다')
    if cat == '버그 가능성' and imp in ('높음', '중간'):
        rc = f.get('root_cause') or {}
        if not str(rc.get('site', '')).strip() or not str(rc.get('statement', '')).strip():
            block.append('버그 가능성 🔴🟡 인데 root_cause{site, statement} 가 없다 — 지적 자리와 원인 자리가 다를 수 있다')
        ps = f.get('pattern_sites')
        if not ps or (isinstance(ps, str) and not ps.startswith('unchecked:')):
            block.append('버그 가능성 🔴🟡 인데 pattern_sites(같은 꼴 다른 자리 [{site, verdict}] 또는 "unchecked: 이유")가 없다')
    if f.get('fix_level') == 'symptom' and not str(f.get('why_not_root', '')).strip():
        block.append('fix_level=symptom 인데 why_not_root(원인 자리를 고치지 않는 이유)가 없다')
    ap = f.get('additive_patch')
    if ap:
        if not (isinstance(ap, dict) and ap.get('patched_site') and ap.get('cause_site') and ap.get('evidence')):
            block.append('additive_patch 는 {patched_site, cause_site, evidence} 가 다 있어야 한다')
        if cat != '설계 판정':
            note.append(f"additive_patch → category {cat!r} 를 '설계 판정' 으로(사용자 결정 Q2 — 증상 자리 덧붙이기는 [설계 판정] 으로 게시)")
            f['category'] = '설계 판정'
    if f.get('cert_risk'):
        f['cert_risk'] = cert_priority(f['cert_risk'])
    if block and not enforced(today):
        return [], [grace_note() + ': ' + b for b in block] + note
    return block, note


def cert_mismatch(f: Dict) -> Optional[str]:
    """중요도가 채워진 뒤 — CERT 등급과 크게 어긋나면 이유 문장(needs_judgment 용)."""
    lv = (f.get('cert_risk') or {}).get('level')
    imp = f.get('importance')
    if lv == 'L1' and imp == '낮음':
        return 'CERT L1 인데 중요도 낮음 🟢 — 보안 등급과 우리 중요도가 크게 어긋난다(rules/보안코딩-CERT-규칙.md §0)'
    if lv == 'L3' and imp == '높음':
        return 'CERT L3 인데 중요도 높음 🔴 — 서버 비정상 종료면 맞을 수 있다, 사람이 본다(rules/보안코딩-CERT-규칙.md §0)'
    return None


def additive_header(f: Dict) -> str:
    """게시 첫 줄 꼬리 — 원인 자리 → 이 PR 이 고친 자리(사용자 결정 Q2)."""
    ap = f.get('additive_patch') or {}
    if not isinstance(ap, dict) or not ap.get('cause_site'):
        return ''
    return f" — 증상 자리 덧붙이기: 원인 자리 {ap.get('cause_site')} → 이 PR 이 고친 자리 {ap.get('patched_site', '?')}"
