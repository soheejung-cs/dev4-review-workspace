"""규칙 ID 꼴 — 하네스가 `rules/*.md` 판정 행과 finding 의 rule_ids 를 읽는 한 곳(H-28).

예전에는 context_pack(`[A-Z]{2,5}-\\d+`)·finding.json(`^[A-Z]{2,5}-\\d{2}$`)·adjudicate(`[A-Z]{2,5}-\\d{2}`) 가 "대문자-숫자 2자리" 만
받아, 규칙 문서에 실제로 있는 꼴 `MEAS-R-26`(§6)·`APX-A-01`(부록)·`A01`(17장 안티패턴)·`PRIO-04.5`(§5)·`INV-1`(설계 §2) 을 못 읽었다 —
행이 팩에 주입되지 않고, 그 ID 를 인용한 finding 은 스키마 실패로 requery 로 갔다. 꼴을 여기 하나에 두고 셋이 같이 쓴다.
`harness/schemas/finding.json`·`plan.json` 의 rule_ids pattern 은 JSON 이라 import 할 수 없다 — `ID_PATTERN` 과 같은 문자열을 두고
tests/test_rule_ids.py 가 둘이 같은지 본다.

  ID 꼴     접두(대문자 2~6) [-하위(대문자 1~2)] -번호(1~3자리) [.소수]   예) MEM-03, MEAS-R-26, APX-A-01, PRIO-04.5, INV-1
            또는 대문자 1개 + 번호 2~3자리                                 예) A01 (17장 안티패턴 표)
            또는 SEI CERT: 범주 3글자 + 두 자리 + 언어 접미 -C|-CPP        예) EXP34-C, MEM30-C, EXP54-CPP (rules/보안코딩-CERT-규칙.md)
  축(axis)  번호 앞 부분: MEAS-R-26 → MEAS-R, APX-A-01 → APX-A, A01 → A, PRIO-04.5 → PRIO. CERT ID 는 모두 축 'CERT' —
            성능규칙집의 MEM·INT 축과 섞이지 않게(CERT 행은 팩의 축 주입이 아니라 preamble 조건부 주입으로 들어간다, pipeline.n_review_request)
  판정 행   `| <ID 칸> | …` 로 시작하는 표 행. ID 칸이 `BR-04/A59` 처럼 둘이면 둘 다 그 행의 ID 다.
"""
import re
from typing import Iterable, List, Optional, Set

ID_PATTERN = r'^(?:[A-Z]{2,6}(?:-[A-Z]{1,2})?-\d{1,3}(?:\.\d+)?|[A-Z]\d{2,3}|[A-Z]{3}\d{2}-(?:C|CPP))$'
# SEI CERT C/C++ 규칙·권고 ID(EXP34-C, EXP54-CPP) — 사용자 승인 2026-12-16(반성-및-제안 §7-1). 자바 판(-J) 등 다른 접미는 받지 않는다
CERT_RE = re.compile(r'^[A-Z]{3}\d{2}-(?:C|CPP)$')
ID_RE = re.compile(ID_PATTERN)
# 문장 속 인용을 찾는 꼴. 한 글자 꼴(A01)은 줄 번호 표기(L26)와 겹치므로 여기서는 찾지 않는다 — 그 꼴은 판정 행의 ID 칸으로만 안다
_MENTION_RE = re.compile(r'\b([A-Z]{2,6}(?:-[A-Z]{1,2})?-\d{1,3}(?:\.\d+)?)(?![\d.]*\d)')
# 문장 속 CERT 인용(EXP34-C, EXP54-CPP) — 앞뒤가 영숫자가 아니어야 한다(EXP34-CX 는 아니다). \b 를 쓰지 않는 것은
# 한글 조사가 붙은 'EXP34-C를' 도 찾기 위해서다(파이썬 re 에서 한글은 \w 라 \b 가 서지 않는다)
_CERT_MENTION_RE = re.compile(r'(?<![A-Za-z0-9])([A-Z]{3}\d{2}-(?:CPP|C))(?![A-Za-z0-9])')
# 예전 판정기가 문장 속에서 알던 꼴 — 그 집합은 그대로 '아는 ID' 로 남긴다(전에 통과하던 finding 이 새로 거절되지 않게)
_LEGACY_MENTION_RE = re.compile(r'\b([A-Z]{2,5}-\d{2})\b')
_SPLIT_RE = re.compile(r'[/,\s]+')


def is_rule_id(s: str) -> bool:
    return bool(ID_RE.match(s or ''))


def axis(rule_id: str) -> str:
    """번호 앞 부분 — 축 표의 이름. MEAS-R-26 → 'MEAS-R', A01 → 'A', EXP34-C → 'CERT'."""
    if CERT_RE.match(rule_id or ''):
        return 'CERT'
    m = re.match(r'^([A-Z]+(?:-[A-Z]{1,2})?)-?\d', rule_id)
    return m.group(1) if m else rule_id


def row_ids(line: str) -> List[str]:
    """판정 행이면 ID 칸의 ID 목록(`BR-04/A59` → ['BR-04', 'A59']), 아니면 []. 머리 행(`| ID |`)·구분 행은 []."""
    if not line.startswith('|'):
        return []
    cell = line.split('|', 2)[1].strip()
    parts = [p for p in _SPLIT_RE.split(cell) if p]
    if not parts or not all(is_rule_id(p) for p in parts):
        return []
    return parts


def violated_axes(line: str) -> Set[str]:
    """행 문장이 'X 위반'·'위반 X' 로 가리키는 규칙의 축 — 17장 안티패턴(A01 → ALLOC-01 위반) 행이 그 축과 함께 주입되게."""
    out = set()
    for m in re.finditer(r'위반\s+([A-Z][A-Z0-9-]*\d)|([A-Z][A-Z0-9-]*\d)\s+위반', line):
        rid = m.group(1) or m.group(2)
        if is_rule_id(rid):
            out.add(axis(rid))
    return out


def known_ids(rules_text: str) -> Set[str]:
    """판정기가 아는 규칙 ID: rules/*.md 판정 행의 ID 전부(모든 꼴) + 문장 속 인용(예전 꼴과 새 꼴)."""
    ids = set(_LEGACY_MENTION_RE.findall(rules_text)) | set(_MENTION_RE.findall(rules_text)) | set(_CERT_MENTION_RE.findall(rules_text))
    for line in rules_text.split('\n'):
        ids.update(row_ids(line))
    return ids


def normalize(rule_ids: Optional[Iterable[str]]) -> List[str]:
    """finding 의 rule_ids 정리 — `BR-04/A59` 처럼 판정 행의 ID 칸을 그대로 옮긴 것은 나누고, 공백을 걷고, 순서를 지켜 중복을 뺀다."""
    out = []
    for r in rule_ids or []:
        for p in _SPLIT_RE.split(str(r).strip()):
            if p and p not in out:
                out.append(p)
    return out


# ---- 등록부 규칙 인용 집계(은퇴 후보) — 반성-및-제안 §2.4·§7-6, 사용자 결정 2026-12-16 Q4 "한번에 해" ----
# 산출물·프로젝트 문서에서 `#NNN`(세 자리, 뒤에 숫자 없음)을 센다. 보드 카드·이슈 번호 같은 세 자리 잡음이 인용 쪽에 섞이므로
# '인용 0' 은 하한이다(실제로는 더 적게 인용됐을 수 있다 — 0 이면 확실히 0). 스킬·등록부 자신은 구조상 인용이라 세지 않는다.
CITE_ROOTS = ('~/dev/utils/harness-out', '~/dev/docs/claude-workspace/projects', '~/dev/docs/claude-workspace/memory',
              '~/dev/docs/dev4-review-workspace/references/놓친지적-반성.md')
_CITE_RE = re.compile(r'#(\d{3})(?!\d)')
_RULE_HEAD = re.compile(r'^\*\*\[자가진화 규칙 #(\d{3})\]\*\*')


def registry_rules(path: str) -> dict:
    """{번호: 상태} — 상태는 '판단 규칙'·'자동화됨'·'자동화 대기'·'은퇴'·'합침'·'대기열 이관'·'?' (규칙 블록의 상태:/기계화: 줄로)."""
    out, cur = {}, None
    for l in open(path, encoding='utf-8'):
        m = _RULE_HEAD.match(l)
        if m:
            cur = m.group(1); out[cur] = '?'
            l = l[m.end():]
        if cur is None:
            continue
        for k in ('은퇴', '합침', '대기열 이관', '자동화됨', '자동화 대기', '판단 규칙'):
            if k in l and ('상태:' in l or '기계화:' in l) and (out[cur] == '?' or k in ('은퇴', '합침', '대기열 이관')):
                out[cur] = k
                break
        if l.startswith('## ') or l.startswith('---'):
            cur = None
    return out


def cite_counts(roots=CITE_ROOTS, since_days: int = 90, exts=('.md', '.json', '.jsonl'), max_bytes=2_000_000) -> dict:
    import os
    import time
    cut = time.time() - since_days * 86400
    cnt = {}
    for r in roots:
        r = os.path.expanduser(r)
        files = [r] if os.path.isfile(r) else [os.path.join(d, f) for d, _, fs in os.walk(r) for f in fs]
        for p in files:
            try:
                st = os.stat(p)
            except OSError:
                continue
            if not p.endswith(exts) or st.st_mtime < cut or st.st_size > max_bytes:
                continue
            try:
                txt = open(p, encoding='utf-8', errors='replace').read()
            except OSError:
                continue
            for n in _CITE_RE.findall(txt):
                cnt[n] = cnt.get(n, 0) + 1
    return cnt


def main(argv=None):
    import argparse
    import os
    ap = argparse.ArgumentParser(description='규칙 ID 도구 — cite: 등록부 규칙의 인용 집계(은퇴 후보)')
    ap.add_argument('cmd', choices=['cite'])
    ap.add_argument('--registry', default=os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))),
                                                    'references', '자가진화-규칙.md'))
    ap.add_argument('--since-days', type=int, default=90)
    ap.add_argument('--roots', default=','.join(CITE_ROOTS))
    a = ap.parse_args(argv)
    rules = registry_rules(a.registry)
    cnt = cite_counts(a.roots.split(','), a.since_days)
    live = {n: s for n, s in rules.items() if s not in ('은퇴', '합침', '대기열 이관')}
    zero = sorted(n for n in live if not cnt.get(n))
    print(f'등록부 규칙 {len(rules)} · 살아 있음 {len(live)} · 최근 {a.since_days}일 인용 0: {len(zero)} (하한 — 세 자리 잡음이 인용 쪽에 섞인다)')
    by = {}
    for n in zero:
        by.setdefault(live[n], []).append('#' + n)
    for s, ns in sorted(by.items()):
        print(f'  {s} {len(ns)}: ' + ' '.join(ns))
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
