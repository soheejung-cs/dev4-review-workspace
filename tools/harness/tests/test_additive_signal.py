"""덧붙이기 신호 계수기(반성-및-제안 §2.2 ⑩-5) — 실험 #171 의 실제 수정(c84275722: 기존 if 에 `op_type != 0 &&`)이 표시되는가,
원인 함수·분기 정리는 표시하지 않는가. 실행: python3.11 -m unittest tools.harness.tests.test_additive_signal"""
import unittest

from tools.harness import additive_signal as AS
from tools.harness import implement_gate as IG

FIX_171 = """--- a/src/optimizer/rewriter/query_rewrite_term.c
+++ b/src/optimizer/rewriter/query_rewrite_term.c
@@ -1836 +1836,3 @@ qo_converse_sarg_terms (PARSER_CONTEXT * parser, PT_NODE * where, bool in_tree)
-	      if (arg1_arg1 && arg2_arg1)
+	      /* An operator without a converse keeps both minus signs, if (x) in a comment does not count */
+	      if (op_type != 0 && arg1_arg1 && arg2_arg1)
"""

TWO_GUARDS = """--- a/src/a.c
+++ b/src/a.c
@@ -10,0 +11,4 @@ f
+  if (p == NULL)
+    return ER_FAILED;
+  else if (n < 0)
+    goto exit;
"""

MERGE = """--- a/src/a.c
+++ b/src/a.c
@@ -10,2 +10 @@ f
-  if (a)
-    if (b)
+  if (a && b)
"""


def fn(name):
    return lambda f, line: name


class AdditiveSignalTest(unittest.TestCase):
    def test_fix_171_guard_conjunct(self):
        rows = AS.count(FIX_171, fn('qo_converse_sarg_terms'))
        self.assertEqual([(r['net_branches'], r['net_conds']) for r in rows], [(0, 1)])   # 주석 속 if 는 세지 않는다
        self.assertEqual(len(AS.flagged(rows)), 1)
        self.assertEqual(AS.flagged(rows, ['src/optimizer/rewriter/query_rewrite_term.c:qo_converse_sarg_terms']), [])   # 원인 함수면 표시 안 함

    def test_two_new_branches(self):
        rows = AS.count(TWO_GUARDS, fn('f'))
        self.assertEqual(rows[0]['net_branches'], 2)
        self.assertEqual(len(AS.flagged(rows)), 1)

    def test_merging_branches_is_not_flagged(self):
        rows = AS.count(MERGE, fn('f'))
        self.assertEqual((rows[0]['net_branches'], rows[0]['net_conds']), (-1, 1))
        self.assertEqual(AS.flagged(rows), [])

    def test_cause_functions_from_plan(self):
        plan = {'root_cause': {'cause': {'site': 'src/parser/type_checking.c:pt_converse_op'}},
                'changes': [{'file': 'a.c', 'function': 'qo_x', 'role': 'root-fix'}, {'file': 'b.c', 'function': 'qo_y', 'role': 'defense'}]}
        self.assertEqual(IG.cause_functions(plan), ['pt_converse_op', 'qo_x'])
        self.assertEqual(IG.cause_functions({'root_cause': {'cause': {'site': 'src/a.c:120'}}, 'changes': []}), [])


if __name__ == '__main__':
    unittest.main()


class ConcurrencySignalTest(unittest.TestCase):
    """lock-free 변경은 사람 리뷰 필수(자가진화 #220), 더해진 sleep 은 참고 — 2026-12-30."""
    DIFF = '''+++ b/src/query/xasl_cache.c
@@ -10,3 +10,6 @@ f (void)
   int a;
+  if (!ATOMIC_CAS_32 (&e->cnt, old, old + 1))
+    thread_sleep (1);
-  x = ATOMIC_LOAD_64 (&e->t);
+  /* ATOMIC_INC_32 in a comment is not a change */
+  er_log ("sleep (1) in a string");
+++ b/docs/note.md
@@ -1,1 +1,2 @@
+std::atomic<int> x;
'''

    def test_signals(self):
        s = AS.concurrency_signals(self.DIFF)
        self.assertEqual([(r['sign'], r['line']) for r in s['lockfree']], [('+', 11), ('-', 11)])
        self.assertEqual([r['line'] for r in s['sleep']], [12])
        n = AS.concurrency_notes(s)
        self.assertTrue(n[0].startswith('⚠ lock-free') and 'sleep' in n[1])

    def test_gate(self):
        s = AS.concurrency_signals(self.DIFF)
        self.assertIn('questions', AS.lockfree_gate_issue(s, {'questions': ['구조안으로 갈까요']}))
        self.assertIsNone(AS.lockfree_gate_issue(s, {'questions': ['CAS 를 ATOMIC_CAS_32 한 번으로 바꾸는 lock-free 변경을 사람 리뷰로 확인받을까요']}))
        self.assertIsNone(AS.lockfree_gate_issue({'lockfree': [], 'sleep': []}, {}))
