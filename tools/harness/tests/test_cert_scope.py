"""CERT 소절 조건부 주입(사용자 결정 2026-12-16 Q3) — 메모리·정수·오류 경로를 건드린 diff 에만, 건드린 축의 행만.
실행: cd dev4-review-workspace && python3.11 -m unittest tools.harness.tests.test_cert_scope"""
import unittest

from tools.harness import cert_scope as CS


def diff(*lines, f='src/query/a.c'):
    return '\n'.join([f'--- a/{f}', f'+++ b/{f}', '@@ -1,3 +1,3 @@'] + list(lines)) + '\n'


class CertScopeTest(unittest.TestCase):
    def test_untouched_is_empty(self):
        self.assertEqual(CS.section(diff('-  if (a && b)', '+  if (op != 0 && a && b)')), '')

    def test_comment_lines_do_not_count(self):
        self.assertEqual(CS.touches(diff('+  /* free_and_init is done by the caller; er_set too */', '+ * malloc')), {})

    def test_axes(self):
        h = CS.touches(diff('+  p = db_private_alloc (thread_p, n);', '+  x = (int) d;', '+  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_FAILED, 0);'))
        self.assertEqual(sorted(h), ['error', 'integer', 'memory'])

    def test_non_source_files_ignored(self):
        self.assertEqual(CS.touches(diff('+free (p);', f='docs/a.md')), {})

    def test_section_has_checklist_and_only_touched_rows(self):
        s = CS.section(diff('+  goto exit_on_error;'))
        self.assertIn('### 0. 정확성·메모리 안전', s)       # 성능규칙집 18장 소절이 실린다
        self.assertIn('| ERR33-C |', s)
        self.assertNotIn('| MEM30-C |', s)                  # 메모리 축은 건드리지 않았다
        self.assertNotIn('| CON43-C |', s)                  # 동시성 행은 싣지 않는다


if __name__ == '__main__':
    unittest.main()
