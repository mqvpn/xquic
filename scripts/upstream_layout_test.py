#!/usr/bin/env python3
# Copyright (c) 2026, mp0rta
import unittest

from upstream_layout import meaning, relayout


class UpstreamLayout(unittest.TestCase):
    def check(self, base, ours, expected):
        self.assertEqual(relayout(base, ours), expected)
        self.assertEqual(relayout(base, expected), expected)
        self.assertEqual(meaning(ours), meaning(expected))

    def test_layout_only_change_is_undone(self):
        base = 'int\nf(int a,\n  int b)\n{\n    return a;\n}\n'
        self.check(base, 'int f(int a, int b) {\n  return a;\n}', base)

    def test_fork_code_keeps_its_layout(self):
        self.check('a = 1;\nb  =  2;\n', 'a = 1;\n\nx  = 3;\nb = 2;\n',
                   'a = 1;\n\nx  = 3;\nb  =  2;\n')

    def test_changed_line_keeps_its_layout(self):
        # Upstream puts the brace of a wrapped condition on its own line.
        ours = 'if (!a) {\n    c = 1;\n}\n'
        self.check('if (a\n    && b)\n{\n    c  =  1;\n}\n', ours,
                   'if (!a) {\n    c  =  1;\n}\n')
        self.check('f(a,b);\n', 'f(a, b, c);\n', 'f(a, b, c);\n')

    def test_block_at_another_depth_keeps_its_indentation(self):
        base = ('void\nf(void)\n{\n    if (a) {\n        if (b)\n        {\n'
                '            /* one\n             * two */\n            c = 1;\n'
                '        }\n    }\n}\n')
        # The fork dropped the outer block: upstream's lines, one level out.
        self.check(base,
                   'void\nf(void)\n{\n    if (b) {\n        /* one * two */\n'
                   '        c  =  1;\n    }\n}\n',
                   'void\nf(void)\n{\n    if (b) {\n        /* one\n         * two */\n'
                   '        c = 1;\n    }\n}\n')
        # The fork wrapped the block: one level in.
        self.check('void\nf(void)\n{\n    c = 1;\n    d =  2;\n}\n',
                   'void\nf(void)\n{\n    if (x) {\n        c = 1;\n        d = 2;\n    }\n}\n',
                   'void\nf(void)\n{\n    if (x) {\n        c = 1;\n        d =  2;\n    }\n}\n')
        # Ours has upstream's outer brace elsewhere than in column 0.
        base = 'extern "C" {\ntypedef enum {\n    A  = 0\n} e;\n\n/* one\n * two */\nint a;\n'
        self.check(base, 'extern "C" {\ntypedef enum { A = 0 } e;\n\n/* one * two */\nint a;\n', base)
        # A function body that was a nested block upstream starts in column 0.
        self.check('int\ng(void)\n{\n    if (a)\n    {\n        return 1;\n    }\n}\n',
                   'int\ng(void)\n{\n    h();\n}\n\nint\nk(void)\n{\n    return 1;\n}\n',
                   'int\ng(void)\n{\n    h();\n}\n\nint\nk(void)\n{\n    return 1;\n}\n')

    def test_rewrapped_comment_is_undone(self):
        base = '/* one\n * two */\nint a;\n'
        self.check(base, '/* one * two */\nint a;\n', base)

    def test_changed_comment_is_kept(self):
        ours = '/* three */\nint a;\n'
        self.check('/* one */\nint a;\n', ours, ours)

    def test_bytes_and_line_ends_survive(self):
        base = 'int a;  // \udcff\r\nint b;\r\n'
        self.check(base, 'int a; // \udcff\r\nint b;\r\n', base)

    def test_meaning_sees_what_tokens_do_not(self):
        for one, other in (('#define A (x)\n', '#define A(x)\n'),
                           ('#define A b\nc\n', '#define A b c\n'),
                           ('a = b + +c;', 'a = b ++c;'),
                           ('a = b & &c;', 'a = b &&c;')):
            self.assertNotEqual(meaning(one), meaning(other))
        self.assertEqual(meaning('#define A(x) \\\n  x\n'),
                         meaning('#define  A(x)  \\\n x\n'))


if __name__ == '__main__':
    unittest.main()
