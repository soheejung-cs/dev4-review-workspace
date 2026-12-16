"""덧붙이기 신호 계수기 — 바뀐 함수마다 더한·지운 조건 분기와 조건 항을 센다(참고 출력, 실패로 쓰지 않는다).

근거: 사용자 지시 2026-12-16 "코드를 짜거나 패치할때 덧붙이지 말고 근본적 문제를 지적해 줬으면 좋겠음", 승인된 반성-및-제안 §2.2 ⑩-5·§4.2 우선 1.
등록부의 덧붙이기 사례(#090·#138·#162·#171 …)는 모두 "증상이 보인 함수에 조건을 하나 더" 였다. 계수기는 그 모양을 숫자로 보여 줄 뿐이고,
덧붙이기인지 판정은 사람·plan 의 root_cause 가 한다 — 정본 `harness/근본원인-우선.md` 원칙 2·4.

  분기     더한/지운 코드 줄 중 `if (`·`else if (`·`switch (`·`case …:`·`default:`·`while (` 로 시작하는 줄(주석 줄 제외).
  조건 항  분기 줄의 `&&`·`||` 수 — 기존 if 에 항을 하나 붙인 수정(#171 의 `op_type != 0 &&`)은 분기 0·조건 항 +1 로 보인다.
  표시     순증가 분기 ≥ MIN_NET_BRANCHES, 또는 분기는 그대로인데 조건 항이 늘고(≥ MIN_NET_CONDS) 지운 분기가 없는 함수 — 단 plan 의
           root_cause 원인 함수(cause_fns)는 표시하지 않는다(원인 자리에서 조건을 고치는 것은 덧붙이기가 아니다).
  한계     줄 단위 정규식이다. 여러 줄에 걸친 조건의 둘째 줄 `&&` 는 분기 줄이 아니라 세지 않는다(놓침 쪽). 매크로 안 분기도 못 본다.

사용(단독): python3.11 -m tools.harness.additive_signal <diff>   → 함수 대신 파일 단위로 센다(그래프 없이)
"""
import re
import sys
from typing import Callable, Dict, Iterable, List, Optional

# 문턱 — 실험 #171(2026-12-16, claude-workspace projects/harness-evolution-20261216/실험-171.md)로 정했다:
# 실제 수정(c84275722)은 분기 0·조건 항 +1 이었다. 분기 순증가만 보면(제안 초안 ≥ 2) 이 꼴을 놓친다.
MIN_NET_BRANCHES = 2
MIN_NET_CONDS = 1

_BRANCH = re.compile(r'^\s*(?:\}\s*)?(?:else\s+)?(?:if|switch|while)\s*\(|^\s*(?:case\b[^:]*|default\s*):')
_COMMENT = re.compile(r'^\s*(?:/\*|\*|//)')
_SRC = ('.c', '.cpp', '.h', '.hpp', '.cc')


def _strip(code: str) -> str:
    code = re.sub(r'/\*.*?\*/|//.*$', '', code)
    return re.sub(r'"(?:\\.|[^"\\])*"', '""', code)


def count(diff_text: str, fn_of: Optional[Callable[[str, int], Optional[str]]] = None) -> List[Dict]:
    """[{file, function, branches_added, branches_removed, conds_added, conds_removed, net_branches, net_conds}] — 바뀐 분기가 있는 함수만.
    fn_of(file, new_line) → 함수 이름(없으면 파일 단위 '(file)'). 지운 줄은 그 자리의 새 파일 줄 번호로 함수를 찾는다."""
    rows: Dict = {}
    f = None
    n = 0
    for l in diff_text.split('\n'):
        if l.startswith('+++ '):
            f = l[6:] if l.startswith('+++ b/') else l[4:]
            continue
        if l.startswith('--- '):
            continue
        m = re.match(r'@@ -\d+(?:,\d+)? \+(\d+)', l)
        if m:
            n = int(m.group(1)) - 1
            continue
        if not f or not f.endswith(_SRC) or not l[:1] in ('+', '-', ' '):
            continue
        if l[:1] == ' ':
            n += 1
            continue
        line = n + 1 if l[:1] == '+' else max(n + 1, 1)
        if l[:1] == '+':
            n += 1
        code = l[1:]
        if _COMMENT.match(code):
            continue
        code = _strip(code)
        if not _BRANCH.search(code):
            continue
        fn = (fn_of(f, line) if fn_of else None) or '(file)'
        r = rows.setdefault((f, fn), {'file': f, 'function': fn, 'branches_added': 0, 'branches_removed': 0, 'conds_added': 0, 'conds_removed': 0})
        k = 'added' if l[:1] == '+' else 'removed'
        r['branches_' + k] += 1
        r['conds_' + k] += code.count('&&') + code.count('||')
    out = []
    for r in rows.values():
        r['net_branches'] = r['branches_added'] - r['branches_removed']
        r['net_conds'] = r['conds_added'] - r['conds_removed']
        out.append(r)
    return sorted(out, key=lambda r: (r['file'], r['function']))


def flagged(rows: Iterable[Dict], cause_fns: Iterable[str] = ()) -> List[Dict]:
    """표시할 함수 — 분기 순증가 ≥ MIN_NET_BRANCHES, 또는 분기 순증가 ≥ 0 이고 조건 항 순증가 ≥ MIN_NET_CONDS(기존 분기에 항을 붙임).
    분기를 합쳐 항이 는 정리(분기 순증가 < 0)는 표시하지 않는다. 원인 함수(cause_fns — 이름 끝 조각으로 비교)는 뺀다."""
    causes = {c.split('::')[-1].split(':')[-1].strip() for c in cause_fns if c}
    out = []
    for r in rows:
        if r['function'].split('::')[-1] in causes:
            continue
        guard_added = r['net_branches'] >= 0 and r['net_conds'] >= MIN_NET_CONDS
        if r['net_branches'] >= MIN_NET_BRANCHES or guard_added:
            out.append(r)
    return out


def note(r: Dict, has_cause: bool = True) -> str:
    """표시 줄. has_cause=False 면 plan 에 원인 자리(root_cause)가 없어 원인 함수인지 모른다는 말로."""
    who = '원인 함수가 아닌데' if has_cause else '원인 자리(plan.root_cause)가 없는데'
    return ('%s %s: 분기 +%d/-%d, 조건 항 +%d/-%d — %s 조건이 늘었다. 고치는 자리가 원인 자리인가, 갈래마다 같은 검사를 복사하지 않았나'
            '(harness/근본원인-우선.md 원칙 2·4)' % (r['file'], r['function'], r['branches_added'], r['branches_removed'],
                                                  r['conds_added'], r['conds_removed'], who))

if __name__ == '__main__':
    d = open(sys.argv[1], encoding='utf-8', errors='replace').read() if len(sys.argv) > 1 else sys.stdin.read()
    rows = count(d)
    for r in rows:
        print('%-60s 분기 %+d (+%d/-%d) 조건 항 %+d' % (r['file'] + ' ' + r['function'], r['net_branches'], r['branches_added'],
                                                       r['branches_removed'], r['net_conds']))
    for r in flagged(rows):
        print('⁺ ' + note(r))
