"""CERT 소절 조건부 주입 — diff 가 메모리·정수·오류 경로를 건드릴 때만 리뷰 preamble 에 CERT 체크리스트를 넣는다.

사용자 결정 2026-12-16 Q3 "건드릴 때만 해"(반성-및-제안 §9): 매 리뷰에 넣으면 문맥이 늘고(하네스-작성-규칙 C-01),
안 넣으면 정확성·메모리 안전 층이 리뷰 입력에 없다. 그래서 결정론으로 '건드렸나' 를 가르고, 건드린 축의 행만 싣는다.

  판정   diff 의 더한·지운 코드 줄(주석 줄 제외)에서 축마다 정규식 하나:
           memory  — 할당·해제·복사 API(malloc·free_and_init·db_private_*·parser_free_tree·memcpy·sprintf·pr_clear_value …)
           integer — 정수 형 캐스트, 시프트, 나눗셈·나머지, 넘침 경계 상수·매크로(INT_MAX·OR_CHECK_*_OVERFLOW …)
           error   — 오류 상태 API(er_set·er_errid·er_clear·ASSERT_ERROR …)·ER_ 코드·정리 라벨로 가는 goto
  싣는 것 성능규칙집 18장 「0. 정확성·메모리 안전」 소절 전체 + rules/보안코딩-CERT-규칙.md 판정 표 중 건드린 축(메·정·오)의 행.
          동시성(동) 행은 싣지 않는다 — 결정 범위가 메모리·정수·오류다(동시성은 성능 §2·설계 INV 가 이미 의무 항목).
  한계   정규식이라 매크로 안에 숨은 할당·오류 설정은 못 본다(놓침 쪽). 반대로 주석이 아닌 문자열 안 낱말은 잡는다(과잉 쪽, 몇 줄 늘 뿐).

사용(단독): python3.11 -m tools.harness.cert_scope <pr.diff>   → 축별 적중과 주입할 소절을 표준출력에
"""
import os
import re
import sys
from typing import Dict, List, Tuple

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
RULEBOOK = os.path.join(ROOT, 'references', 'C-Cpp-성능규칙집.md')
CERT_RULES = os.path.join(ROOT, 'rules', '보안코딩-CERT-규칙.md')
SECTION_HEAD = '### 0. 정확성·메모리 안전'

AXES = {
    'memory': re.compile(r'\b(?:malloc|calloc|realloc|free|free_and_init|db_private_(?:alloc|free|free_and_init|realloc|strdup)|'
                         r'db_ws_(?:alloc|free)|parser_(?:alloc|free_tree|free_node|copy_tree)|memcpy|memmove|memset|strcpy|strncpy|'
                         r'strcat|strncat|sprintf|snprintf|alloca|pr_clear_value|pr_free_value|db_value_clear|db_value_free|'
                         r'qfile_(?:close|destroy|free)_list\w*|os_malloc|os_free)\b|\bnew\s+[A-Za-z_]|\bdelete(?:\s*\[\])?\s+[A-Za-z_(]'),
    'integer': re.compile(r'\(\s*(?:unsigned\s+|signed\s+)?(?:char|short|int|long(?:\s+long)?|INT8|INT16|INT32|INT64|UINT8|UINT16|UINT32|'
                          r'UINT64|DB_BIGINT|size_t|ssize_t)\s*\)|<<|>>|\s[/%]\s|[/%]=|\b(?:INT_MAX|INT_MIN|UINT_MAX|LLONG_MAX|LLONG_MIN|'
                          r'SHRT_MAX|SHRT_MIN|DB_INT32_MAX|DB_INT32_MIN|DB_BIGINT_MAX|DB_BIGINT_MIN|OR_CHECK_\w*OVERFLOW|'
                          r'__builtin_\w+_overflow|lround|llround|floor|ceil|round|trunc)\b'),
    'error': re.compile(r'\b(?:er_set\w*|er_errid\w*|er_clear|er_has_error|ASSERT_ERROR\w*|ER_[A-Z0-9_]+)\b|'
                        r'\bgoto\s+(?:exit|end|error|err|cleanup|exit_on_error|on_error|fail)\w*\b'),
}
AXIS_KO = {'memory': '메', 'integer': '정', 'error': '오'}
_COMMENT = re.compile(r'^\s*(?:/\*|\*|//)')


def touches(diff_text: str) -> Dict[str, List[Tuple[str, str]]]:
    """{axis: [(file, 적중 낱말)]} — 더한·지운 코드 줄만(머리 줄·주석 줄 제외). 소스 파일(.c·.cpp·.h·.hpp·.cc)만."""
    out: Dict[str, List[Tuple[str, str]]] = {}
    f = None
    for l in diff_text.split('\n'):
        if l.startswith('+++ ') or l.startswith('--- '):
            if l.startswith('+++ '):
                f = l[6:] if l.startswith('+++ b/') else l[4:]
            continue
        if not f or not f.endswith(('.c', '.cpp', '.h', '.hpp', '.cc')):
            continue
        if not l[:1] in ('+', '-'):
            continue
        code = l[1:]
        if _COMMENT.match(code) or not code.strip():
            continue
        code = re.sub(r'/\*.*?\*/|//.*$', '', code)
        for ax, rx in AXES.items():
            m = rx.search(code)
            if m:
                out.setdefault(ax, []).append((f, m.group(0).strip()))
    return out


def _section0(rulebook: str = RULEBOOK) -> str:
    try:
        txt = open(rulebook, encoding='utf-8').read()
    except OSError:
        return ''
    i = txt.find(SECTION_HEAD)
    if i < 0:
        return ''
    j = txt.find('\n### ', i + len(SECTION_HEAD))
    return txt[i:j if j > 0 else len(txt)].strip()


def _rows(axes_ko, cert_rules: str = CERT_RULES) -> List[str]:
    try:
        lines = open(cert_rules, encoding='utf-8').read().split('\n')
    except OSError:
        return []
    out = []
    for l in lines:
        cells = [c.strip() for c in l.split('|')]
        if len(cells) > 4 and re.match(r'^[A-Z]{3}\d{2}-(?:C|CPP)$', cells[1]) and cells[3] in axes_ko:
            out.append(l.rstrip())
    return out


def section(diff_text: str, rulebook: str = RULEBOOK, cert_rules: str = CERT_RULES) -> str:
    """preamble 에 넣을 마크다운. 메모리·정수·오류 어느 것도 건드리지 않았으면 빈 문자열."""
    hits = touches(diff_text)
    if not hits:
        return ''
    s0 = _section0(rulebook)
    rows = _rows({AXIS_KO[a] for a in hits}, cert_rules)
    why = '; '.join('%s %d줄(예: %s)' % (a, len(v), ', '.join(sorted({w for _, w in v}))[:80]) for a, v in sorted(hits.items()))
    md = ['## 정확성·메모리 안전 — CERT (이 diff 가 건드림: %s)' % why,
          'diff 가 메모리·정수·오류 경로를 건드려 넣었다(사용자 결정 2026-12-16 Q3). 콜드패스(오류·초기화·종료)에도 적용한다. '
          '지적은 CERT ID 를 `rule_ids` 에 인용하고, 중요도는 CERT 등급이 아니라 우리 기준(🔴🟡🟢)으로 — 정본 `rules/보안코딩-CERT-규칙.md`.', '']
    if s0:
        md += [s0, '']
    if rows:
        md += ['| ID | 판정 문장 | 축 | 이 저장소 사례(등록부) | 위험 | 원문 |', '|---|---|---|---|---|---|'] + rows
    return '\n'.join(md) + '\n'


if __name__ == '__main__':
    d = open(sys.argv[1], encoding='utf-8', errors='replace').read() if len(sys.argv) > 1 else sys.stdin.read()
    s = section(d)
    print(s or '(메모리·정수·오류 경로를 건드리지 않음 — CERT 소절 미주입)')
