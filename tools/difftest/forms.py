#!/usr/bin/env python3
"""forms.py — 한 질의를 '다시 읽히는 꼴' 로 돌려 직접 실행한 결과와 행 수가 맞물리는지 본다(한 빌드 안의 변형 오라클, SA).

계기: 2026-12-30 PR#9629 — 의미 검사가 ORDER BY 의 집계 함수를 지우게 한 수정이 직접 실행(1행)은 통과했고, 그 질의로 만든 뷰(3행)와
바로 뒤에 실행한 집계 없는 같은 질의(plan cache 키 공유)에서 틀렸다. 자기 확인이 직접 실행뿐이라 리뷰어가 잡았다(자가진화 P-03 사례).
질의 재작성·의미 검사·이름 해석·plan cache 를 고친 PR 은 고친 질의 꼴을 이 도구로 돌린다 — 기준 빌드가 없어도 된다.

  python3 tools/difftest/forms.py --install <설치본> --setup setup.sql --q "select 1 x from t order by sum (b)" [--q …] [--qfile f]

꼴(직접 실행한 행 수 n0 과 대조):
  view      create view 로 저장한 뒤 select count(*)            = n0   (저장된 정의가 다시 파싱된다)
  derived   select count(*) from (Q)                            = n0
  ctas      create table as Q 뒤 select count(*)                = n0
  prepared  prepare/execute                                     = n0
  neighbor  Q 를 실행한 뒤 ORDER BY 를 뗀 같은 질의의 행 수       = 그 질의를 /*+ recompile */ 로 실행한 행 수 (plan cache 키 공유)
출력은 질의마다 한 줄 PASS/FAIL 과 꼴별 값. 꼴이 오류면 ERR(직접 실행이 되는 질의에서 꼴만 오류인 것도 FAIL 로 센다 — --allow-err 로 완화).
csql 이 신호로 죽으면 CRASH(그 질의의 어느 꼴까지 돌았는지). 종료 코드: FAIL·CRASH 가 하나라도 있으면 1. 사이드이펙트: --work(기본 ~/dev/scratch/forms-<pid>)에 버릴 DB 를 만들고 끝나면 지운다(--keep).
한계: LIMIT·ORDERBY_NUM 이 있는 질의는 neighbor 를 건너뛴다(ORDER BY 를 떼면 뜻이 달라진다). 선택 목록에 같은 이름의 열이 둘이면 view·ctas 는 ERR.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys


def strip_order_by(q):
    """맨 바깥 ORDER BY 절을 뗀다. LIMIT·FOR 가 있으면 None(뜻이 달라진다)."""
    depth, low = 0, q.lower()
    pos = -1
    for i, ch in enumerate(q):
        if ch == '(':
            depth += 1
        elif ch == ')':
            depth -= 1
        elif depth == 0 and re.match(r'order\s+by\b', low[i:]) and (i == 0 or not (low[i - 1].isalnum() or low[i - 1] == '_')):
            pos = i
    if pos < 0:
        return None
    tail = low[pos:]
    if re.search(r'\b(limit|for\s+orderby_num|orderby_num)\b', tail):
        return None
    return q[:pos].rstrip()


def with_hint(q):
    return re.sub(r'(?i)^\s*select\b', 'select /*+ recompile */', q, count=1)


def build(queries):
    """(sql 줄 목록, [(질의 번호, 꼴, 줄 번호)])."""
    lines, marks = [], []

    def add(stmt, qi=None, form=None):
        lines.append(stmt.rstrip(';') + ';')
        if form:
            marks.append((qi, form, len(lines)))

    for qi, q in enumerate(queries):
        q = q.strip().rstrip(';')
        add('drop view if exists _fv')
        add('drop table if exists _ft')
        add(q, qi, 'direct')
        nb = strip_order_by(q)
        if nb:
            add(nb, qi, 'neighbor')
            add(with_hint(nb), qi, 'neighbor_recompile')
        add('create view _fv as ' + q, qi, 'view_ddl')
        add('select count(*) from _fv', qi, 'view')
        add('select count(*) from (' + q + ') _d', qi, 'derived')
        add('create table _ft as ' + q, qi, 'ctas_ddl')
        add('select count(*) from _ft', qi, 'ctas')
        add("prepare _s from '" + q.replace("'", "''") + "'", qi, 'prepared_ddl')
        add('execute _s', qi, 'prepared')
        add('deallocate prepare _s')
    add('drop view if exists _fv')
    add('drop table if exists _ft')
    return lines, marks


def parse(out):
    """줄 번호 → ('rows', n) | ('value', n) | ('err', 문구). csql -S -i 출력."""
    res, cur, body = {}, None, []
    for line in out.replace('\x00', '').split('\n'):
        m = re.match(r'^=== <Result of \w+ Command in Line (\d+)> ===', line)
        if m:
            cur, body = int(m.group(1)), []
            continue
        m = re.match(r'^In (?:the command from )?line (\d+)', line)
        if m:
            cur, body = -int(m.group(1)), []
            continue
        if cur is None:
            continue
        if cur < 0:
            if line.startswith('ERROR'):
                res[-cur] = ('err', line[6:].strip()[:120])
                cur = None
            continue
        m = re.match(r'^(\d+) rows? selected', line.strip())
        if m:
            n = int(m.group(1))
            vals = [b for b in body if re.match(r'^\s*-?\d+\s*$', b)]
            res[cur] = ('rows', n, int(vals[-1]) if vals else None)
            cur = None
        elif line.startswith('There are no results'):
            body.append(line)
        elif line.strip() and not line.startswith('='):
            body.append(line)
    return res


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--install', required=True, help='설치본 디렉터리($CUBRID)')
    ap.add_argument('--setup', help='테이블을 만드는 SQL 파일(DDL·INSERT)')
    ap.add_argument('--q', action='append', default=[], help='SELECT 한 문장(여러 번)')
    ap.add_argument('--qfile', help='한 줄에 SELECT 한 문장(-- 로 시작하는 줄은 건너뜀)')
    ap.add_argument('--work', help='버릴 DB 를 만들 디렉터리(기본 ~/dev/scratch/forms-<pid>)')
    ap.add_argument('--keep', action='store_true', help='끝나도 --work 를 지우지 않는다')
    ap.add_argument('--allow-err', action='store_true', help='꼴만 오류인 것을 FAIL 로 세지 않는다')
    a = ap.parse_args()
    qs = list(a.q)
    if a.qfile:
        qs += [l.strip() for l in open(a.qfile, encoding='utf-8') if l.strip() and not l.strip().startswith('--')]
    if not qs:
        ap.error('--q 또는 --qfile 이 필요하다')
    inst = os.path.abspath(os.path.expanduser(a.install))
    if not os.path.exists(os.path.join(inst, 'bin', 'csql')):
        sys.exit('설치본이 아니다(bin/csql 없음): ' + inst)
    work = os.path.abspath(os.path.expanduser(a.work or '~/dev/scratch/forms-%d' % os.getpid()))
    os.makedirs(work, exist_ok=True)
    env = dict(os.environ, CUBRID=inst, CUBRID_DATABASES=work, PATH=inst + '/bin:' + os.environ['PATH'], LD_LIBRARY_PATH=inst + '/lib')

    def run(cmd, **kw):
        return subprocess.run(cmd, cwd=work, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, universal_newlines=True, errors='replace', **kw)

    try:
        r = run(['cubrid', 'createdb', '-r', 'formsdb', 'en_US.utf8'])
        if r.returncode != 0:
            sys.exit('createdb 실패: ' + r.stdout[-300:])
        if a.setup:
            r = run(['csql', '-S', '-u', 'dba', 'formsdb', '-i', os.path.abspath(a.setup)])
            if 'ERROR' in r.stdout:
                sys.exit('setup 오류: ' + r.stdout[-400:])
        fails = 0
        for qi, q in enumerate(qs):
            # 질의마다 csql 을 따로 띄운다 — 한 꼴이 프로세스를 죽여도 다음 질의가 돈다
            lines, marks = build([q])
            path = os.path.join(work, 'forms.sql')
            open(path, 'w', encoding='utf-8').write('\n'.join(lines) + '\n')
            r = run(['csql', '-S', '-u', 'dba', 'formsdb', '-i', path])
            res = parse(r.stdout)
            got = {form: res.get(ln) for i, form, ln in marks}
            if r.returncode < 0 or r.returncode > 128:
                done = [form for i, form, ln in marks if res.get(ln)]
                fails += 1
                print('CRASH %s\n      csql 이 신호로 끝났다(rc=%d) — 마지막으로 결과를 낸 꼴: %s. 재현: %s 의 forms.sql(--keep)'
                      % (q[:110], r.returncode, done[-1] if done else '없음', work))
                continue
            d = got.get('direct')
            row, bad = [], []
            if not d or d[0] == 'err':
                print('ERR   %s\n      direct: %s' % (q[:110], d[1] if d else '결과 없음'))
                continue
            n0 = d[1]
            row.append('direct=%d' % n0)
            for form in ('view', 'derived', 'ctas'):
                v, ddl = got.get(form), got.get(form + '_ddl')
                if ddl and ddl[0] == 'err' or not v or v[0] == 'err':
                    msg = (ddl if ddl and ddl[0] == 'err' else v or ('err', '결과 없음'))[1]
                    row.append('%s=ERR(%s)' % (form, msg[:50]))
                    if not a.allow_err:
                        bad.append(form)
                else:
                    row.append('%s=%s' % (form, v[2]))
                    if v[2] != n0:
                        bad.append(form)
            p = got.get('prepared')
            if not p or p[0] == 'err':
                row.append('prepared=ERR')
                if not a.allow_err:
                    bad.append('prepared')
            else:
                row.append('prepared=%d' % p[1])
                if p[1] != n0:
                    bad.append('prepared')
            nb, nr = got.get('neighbor'), got.get('neighbor_recompile')
            if nb and nr and nb[0] == 'rows' and nr[0] == 'rows':
                row.append('neighbor=%d(recompile %d)' % (nb[1], nr[1]))
                if nb[1] != nr[1]:
                    bad.append('neighbor')
            fails += bool(bad)
            print('%s  %s\n      %s%s' % ('FAIL' if bad else 'PASS', q[:110], '  '.join(row), '   <-- ' + ', '.join(bad) if bad else ''))
        print('질의 %d개, FAIL·CRASH %d' % (len(qs), fails))
        return 1 if fails else 0
    finally:
        if not a.keep:
            shutil.rmtree(work, ignore_errors=True)


if __name__ == '__main__':
    sys.exit(main())
