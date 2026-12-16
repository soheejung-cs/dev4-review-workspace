"""GCC 경고 강화 diff — 바뀐 파일을 head·base 두 번 강화 경고로 컴파일해, base 에 없던 경고 중 바뀐 줄 근처(바뀐 함수 안)의 것만 보인다.

근거: 승인된 반성-및-제안 §4.2 우선 1(설치 0) — SEI CERT MSC00-C 권고 "높은 경고 수준으로 깨끗이 컴파일". 참고 출력이다(실패로 쓰지 않는다).
`-Wduplicated-branches` 는 복사한 갈래(덧붙이기) 신호로도 쓴다.

  compile db  빌드 트리의 `compile_commands.unitseam.json`(unitseam.compdb 가 만든 캐시)을 **읽기만** 한다 — 없으면 건너뛰고 이유를 적는다.
              빌드 디렉터리에 아무것도 쓰지 않는다(-o /dev/null). 같은 파일이 SA·CS·SERVER 로 여러 번 있으면 SERVER_MODE → SA_MODE → 첫 항목.
  head·base   head = repo(또는 워크트리)의 파일, base = `git show <base>:<file>` 을 임시 디렉터리에 같은 이름으로. `-iquote <원래 디렉터리>` 로
              "" include 를 잇는다. 헤더는 compile db 의 -I(메인 체크아웃)를 따른다 — 헤더를 바꾼 PR 에서는 근사다.
  비교        (경고 플래그, 메시지) 쌍의 개수를 head·base 파일 전체에서 세어 head 에 더 많은 것만, 그중 head 의 바뀐 함수 범위 안 줄의 것.
  비용        파일당 컴파일 2회(-O2, 흐름 경고는 최적화가 있어야 뜬다). 파일 수 상한 MAX_FILES, 파일당 timeout — 넘으면 건너뜀을 보고한다.
              HARNESS_NO_WARN=1 이면 돌지 않는다.

사용(단독): python3.11 -m tools.harness.gcc_warn --repo ~/dev/sources/cubrid --base upstream/develop src/a.c [src/b.c …]
"""
import argparse
import json
import os
import re
import shlex
import subprocess
import tempfile
from collections import Counter
from typing import Dict, List, Optional, Tuple

FLAGS = ['-Wall', '-Wextra', '-Wnull-dereference', '-Wduplicated-cond', '-Wduplicated-branches', '-Wlogical-op', '-Wshadow', '-Wformat=2']
# -Wextra 의 잡음 큰 둘은 끈다 — CUBRID 는 콜백 시그니처의 안 쓰는 인자·부호 비교가 흔해 새 경고를 가린다(diff 로 걸러도 줄 위치가 섞인다)
QUIET = ['-Wno-unused-parameter', '-Wno-sign-compare']
MAX_FILES = 6          # 파일당 2회 컴파일 × 큰 .c 는 30~60s — run full 한 번에 몇 분 안으로
TIMEOUT = 300
SRC_ROOT = os.path.expanduser('~/dev/sources/cubrid')
_WARN = re.compile(r'^(?P<file>[^:\s]+):(?P<line>\d+):\d+: warning: (?P<msg>.*?) \[(?P<flag>-W[^\]]+)\]$')


def _compdb() -> Tuple[Optional[str], List[Dict]]:
    for mode in ('release', 'debug'):
        p = os.path.expanduser(f'~/dev/build/build_x86_64_{mode}/compile_commands.unitseam.json')
        if os.path.isfile(p) and os.path.getsize(p) > 100:
            try:
                return p, json.load(open(p, encoding='utf-8'))
            except ValueError:
                continue
    return None, []


def _entry(db: List[Dict], rel: str) -> Optional[Dict]:
    cand = [e for e in db if os.path.relpath(e['file'], SRC_ROOT) == rel or e['file'].endswith('/' + rel)]
    for mode in ('-DSERVER_MODE', '-DSA_MODE'):
        for e in cand:
            if mode in (e.get('command') or ' '.join(e.get('arguments', []))):
                return e
    return cand[0] if cand else None


def _compile(e: Dict, src: str, orig_dir: str) -> Tuple[str, List[Tuple[int, str, str]]]:
    args = shlex.split(e.get('command') or ' '.join(shlex.quote(a) for a in e.get('arguments', [])))
    out, skip = [], False
    for a in args:
        if skip:
            skip = False
            continue
        if a in ('-o', '-MF', '-MT', '-MQ'):          # 값이 다음 인자인 출력·의존 파일 옵션 — 빌드 트리에 아무것도 쓰지 않게 뺀다
            skip = True
            continue
        if a in ('-MD', '-MMD') or a.startswith(('-MF', '-MT', '-MQ', '-Werror')):
            continue
        out.append(src if a == e['file'] or os.path.abspath(os.path.join(e['directory'], a)) == e['file'] else a)
    if src not in out:
        out.append(src)
    cmd = out[:1] + ['-iquote', orig_dir] + out[1:] + FLAGS + QUIET + ['-o', os.devnull]
    try:
        r = subprocess.run(cmd, cwd=e['directory'], stdout=subprocess.PIPE, stderr=subprocess.PIPE, universal_newlines=True, timeout=TIMEOUT)
    except subprocess.TimeoutExpired:
        return 'timeout', []
    base = os.path.basename(src)
    ws = []
    for l in r.stderr.splitlines():
        m = _WARN.match(l)
        if m and os.path.basename(m.group('file')) == base:
            ws.append((int(m.group('line')), m.group('flag'), re.sub(r'\s+', ' ', m.group('msg'))))
    return ('ok' if r.returncode == 0 else 'compile-error: ' + r.stderr.strip().splitlines()[-1][:200] if r.stderr.strip() else 'compile-error'), ws


def new_warnings(repo: str, base: str, files: List[str], ranges: Dict[str, List[Tuple[int, int, str]]]) -> Dict:
    """ranges: {file: [(start, end, 함수 이름)]} — head 의 바뀐 함수 범위. 결과 {'ran', 'reason', 'files': {f: 상태}, 'new': [...]}."""
    if os.environ.get('HARNESS_NO_WARN') == '1':
        return {'ran': False, 'reason': 'HARNESS_NO_WARN=1', 'files': {}, 'new': []}
    src = [f for f in files if f.endswith(('.c', '.cpp', '.cc'))]
    if not src:
        return {'ran': False, 'reason': '바뀐 .c/.cpp 없음', 'files': {}, 'new': []}
    dbp, db = _compdb()
    if not db:
        return {'ran': False, 'reason': 'compile_commands.unitseam.json 없음 — unitseam 을 한 번 돌리면 생긴다(빌드 트리 읽기 전용 캐시)', 'files': {}, 'new': []}
    res = {'ran': True, 'compdb': dbp, 'files': {}, 'new': [], 'skipped': []}
    if len(src) > MAX_FILES:
        res['skipped'] = src[MAX_FILES:]
        src = src[:MAX_FILES]
    for f in src:
        e = _entry(db, f)
        if not e:
            res['files'][f] = 'no-compile-command'
            continue
        orig_dir = os.path.dirname(os.path.join(repo, f))
        st_h, wh = _compile(e, os.path.join(repo, f), orig_dir)
        tmp = tempfile.mkdtemp(prefix='gccwarn-')
        try:
            body = subprocess.run(['git', '-C', repo, 'show', f'{base}:{f}'], stdout=subprocess.PIPE, stderr=subprocess.PIPE).stdout
            if body:
                bp = os.path.join(tmp, os.path.basename(f))
                open(bp, 'wb').write(body)
                st_b, wb = _compile(e, bp, orig_dir)
            else:
                st_b, wb = 'new-file', []
        finally:
            subprocess.run(['rm', '-rf', tmp])
        res['files'][f] = f'head {st_h} · base {st_b}'
        surplus = Counter((fl, m) for _, fl, m in wh) - Counter((fl, m) for _, fl, m in wb)
        for ln, fl, m in sorted(wh):
            if surplus[(fl, m)] <= 0:
                continue
            fn = next((n for a, b, n in ranges.get(f, []) if a <= ln <= b), None)
            if fn is None:
                continue
            surplus[(fl, m)] -= 1
            res['new'].append({'file': f, 'line': ln, 'function': fn, 'flag': fl, 'message': m})
    return res


def notes(res: Dict) -> List[str]:
    if not res.get('ran'):
        return [f"GCC 경고 강화 건너뜀: {res.get('reason')}"]
    out = [f"{w['file']}:{w['line']} {w['function']}: 새 경고 {w['flag']} — {w['message'][:160]}" for w in res['new']]
    bad = [f'{f}: {s}' for f, s in res['files'].items() if 'ok' not in s or s.count('ok') < 2]
    if bad:
        out.append('GCC 경고 강화 — 컴파일 상태: ' + '; '.join(bad)[:400])
    if res.get('skipped'):
        out.append(f"GCC 경고 강화 — 파일 상한 {MAX_FILES} 을 넘어 건너뜀: {', '.join(res['skipped'])}")
    if not out:
        out.append('GCC 경고 강화: 바뀐 함수에 새 경고 없음 (' + ', '.join(res['files']) + ')')
    return out


if __name__ == '__main__':
    ap = argparse.ArgumentParser()
    ap.add_argument('--repo', default=SRC_ROOT)
    ap.add_argument('--base', default='HEAD')
    ap.add_argument('files', nargs='+')
    a = ap.parse_args()
    r = new_warnings(a.repo, a.base, a.files, {f: [(1, 10 ** 9, '(file)')] for f in a.files})
    print('\n'.join(notes(r)))
