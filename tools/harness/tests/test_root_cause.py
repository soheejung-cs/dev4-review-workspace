"""근본 원인 우선(harness/근본원인-우선.md) — 게이트 ⑩·판정기 원인 칸·덧붙이기 [설계 판정] 게시·CERT 등급.
사용자 결정 2026-12-16: Q1 2027-01-16 까지 참고 → 그 뒤 실패, Q2 덧붙이기는 [설계 판정] 게시.
실행: python3.11 -m unittest tools.harness.tests.test_root_cause"""
import datetime
import unittest

from tools.harness import adjudicate as AD
from tools.harness import root_cause as RC

REPRO = {'result': 'reproduced'}
ALTS = [{'name': 'a', 'pros': 'p', 'why_not_or_chosen': 'w', 'kind': 'local', 'chosen': True}, {'name': 'b', 'pros': 'p', 'why_not_or_chosen': 'w', 'kind': 'structural'}]
RCAUSE = {'cause': {'site': 'src/q.c:qo_x (STEP 2)', 'statement': 's', 'how_confirmed': 'dynamic'}, 'fix_site': 'cause',
          'pattern': 'p', 'pattern_sites': [{'site': 'src/q.c:qo_x', 'verdict': 'fixed-here'}]}


def plan(**kw):
    p = {'develop_repro': REPRO, 'alternatives': ALTS, 'root_cause': RCAUSE,
         'changes': [{'file': 'src/q.c', 'function': 'qo_x', 'role': 'root-fix', 'what': 'w', 'why': 'y'}], 'tests': [], 'questions': []}
    p.update(kw)
    return p


class FakeGraph:
    class _DB:
        def execute(self, q, args=()):
            class R:
                def __init__(s, rows): s.rows = rows
                def fetchall(s): return s.rows
                def __iter__(s): return iter(s.rows)
            if 'WHERE name=?' in q:
                return R([('src/p.c:pt_conv',)] if args[0] == 'pt_conv' else [])
            return R([('src/a.c:uses_field', 'src/a.c', 1, 3)])
    db = _DB()
    def callers(self, fid): return ['src/q.c:qo_x', 'src/g.c:qo_analyze']


class PlanTest(unittest.TestCase):
    def test_good_plan(self):
        self.assertEqual(RC.plan_issues(plan()), ([], []))

    def test_feature_work_skipped(self):
        self.assertEqual(RC.plan_issues(plan(develop_repro={'result': 'not-applicable'}, root_cause=None)), ([], []))

    def test_missing_root_cause_and_structural(self):
        iss, _ = RC.plan_issues(plan(root_cause=None, alternatives=[dict(ALTS[0])]))
        self.assertTrue(any(i.startswith('⑩-1') for i in iss) and any(i.startswith('⑩-8') for i in iss))

    def test_cause_not_in_root_fix(self):
        iss, _ = RC.plan_issues(plan(changes=[{'file': 'src/q.c', 'function': 'qo_y', 'role': 'symptom-guard'}]))
        self.assertEqual(sorted(i[:3] for i in iss), ['⑩-2', '⑩-4'])

    def test_symptom_fix_needs_reason_and_question(self):
        rc = dict(RCAUSE, fix_site='symptom', fix_site_why='짧다')
        self.assertTrue(any(i.startswith('⑩-3') for i in RC.plan_issues(plan(root_cause=rc))[0]))
        rc['fix_site_why'] = '원인 함수는 공용 API 라 출시 브랜치 호환을 깨므로 이번에는 증상 자리에서 막고 원인은 별도 이슈로 남긴다'
        self.assertFalse(RC.plan_issues(plan(root_cause=rc, questions=['원인 자리(공용 API) 수정을 별도 이슈로 둘까?']))[0])

    def test_pattern_symbols_candidates(self):
        rc = dict(RCAUSE, pattern_symbols=['pt_conv', 'field_x'])
        iss, _ = RC.plan_issues(plan(root_cause=rc), FakeGraph(), read_body=lambda f, a, b: 'p->field_x = 0;')
        self.assertIn('qo_analyze', iss[0])
        self.assertIn('uses_field', iss[0])
        self.assertNotIn('qo_x,', iss[0])            # 이미 판정한 자리

    def test_static_only_note(self):
        rc = dict(RCAUSE, cause=dict(RCAUSE['cause'], how_confirmed='static'))
        self.assertTrue(RC.plan_issues(plan(root_cause=rc))[1][0].startswith('⑩-7'))

    def test_site_parsing(self):
        self.assertEqual([RC._fn_name(s) for s in ('a.c:fn', 'a.c:fn ()', 'a.c:120', 'a.c:ns::m (x)')], ['fn', 'fn', '', 'ns::m'])

    def test_grace_date(self):
        self.assertFalse(RC.enforced(datetime.date(2027, 1, 16)))
        self.assertTrue(RC.enforced(datetime.date(2027, 1, 17)))


BUG = {'id': 'G1-1', 'category': '버그 가능성', 'importance': '중간', 'severity': 'non-blocking'}


class FindingTest(unittest.TestCase):
    def test_grace_then_block(self):
        f = dict(BUG)
        b, n = RC.finding_check(dict(f), datetime.date(2026, 12, 20))
        self.assertEqual(b, [])
        self.assertTrue(n and all(x.startswith('참고(2027-01-16') for x in n))
        b, _ = RC.finding_check(dict(f), datetime.date(2027, 1, 17))
        self.assertEqual(len(b), 3)                  # fix_level·root_cause·pattern_sites

    def test_complete_finding(self):
        f = dict(BUG, fix_level='root', root_cause={'site': 'a.c:fn', 'statement': 's'}, pattern_sites='unchecked: 팩 밖')
        self.assertEqual(RC.finding_check(f, datetime.date(2027, 2, 1)), ([], []))

    def test_symptom_needs_why_not_root(self):
        f = dict(BUG, importance='낮음', fix_level='symptom')
        self.assertEqual(len(RC.finding_check(f, datetime.date(2027, 2, 1))[0]), 1)

    def test_auto_findings_exempt(self):
        self.assertEqual(RC.finding_check(dict(BUG, id='LINT-x-y-1', auto=True), datetime.date(2027, 2, 1)), ([], []))

    def test_additive_patch_posts_as_design(self):
        f = dict(BUG, fix_level='root', root_cause={'site': 'a', 'statement': 's'}, pattern_sites='unchecked: x',
                 additive_patch={'patched_site': 'src/a.c:show_op', 'cause_site': 'src/b.c:converse', 'evidence': ['src/b.c:10']})
        b, n = RC.finding_check(f, datetime.date(2027, 2, 1))
        self.assertEqual((b, f['category']), ([], '설계 판정'))
        h = AD.comment_header(dict(f, importance='중간', layer='설계'))
        self.assertTrue(h.startswith('[설계 리뷰] [설계 판정] 🟡'))
        self.assertIn('원인 자리 src/b.c:converse → 이 PR 이 고친 자리 src/a.c:show_op', h)

    def test_cert_priority(self):
        self.assertEqual(RC.cert_priority({'severity': 3, 'likelihood': 3, 'detectable': False, 'repairable': True}), 
                         {'severity': 3, 'likelihood': 3, 'detectable': False, 'repairable': True, 'priority': 18, 'level': 'L1'})   # EXP34-C
        self.assertEqual(RC.cert_priority({'severity': 3, 'likelihood': 3})['level'], 'L2')        # MEM30-C P9
        self.assertEqual(RC.cert_priority({'severity': 2, 'likelihood': 2})['level'], 'L3')        # MEM31-C P4
        self.assertIn('L1', RC.cert_mismatch({'cert_risk': {'level': 'L1'}, 'importance': '낮음'}))
        self.assertIsNone(RC.cert_mismatch({'cert_risk': {'level': 'L2'}, 'importance': '낮음'}))


if __name__ == '__main__':
    unittest.main()
