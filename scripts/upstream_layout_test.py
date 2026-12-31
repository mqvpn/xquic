#!/usr/bin/env python3
# Copyright (c) 2026, mp0rta
import sys
import unittest

sys.dont_write_bytecode = True
from upstream_layout import meaning, relayout  # noqa: E402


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

    def test_line_at_another_depth_keeps_its_indentation(self):
        base = ('void\nf(void)\n{\n    if (a) {\n        if (b)\n        {\n'
                '            /* one\n             * two */\n            c  =  1;\n'
                '        }\n    }\n}\n')
        # The fork dropped the outer block: its indentation, upstream's spaces.
        self.check(base,
                   'void\nf(void)\n{\n    if (b) {\n        /* one * two */\n'
                   '        c = 1;\n    }\n}\n',
                   'void\nf(void)\n{\n    if (b) {\n        /* one * two */\n'
                   '        c  =  1;\n    }\n}\n')
        # The fork wrapped the block, and whether it indented it is its own.
        base = 'void\nf(void)\n{\n    c = 1;\n    d =  2;\n}\n'
        for inside in '        ', '    ':
            self.check(base,
                       f'void\nf(void)\n{{\n    if (x) {{\n{inside}c = 1;\n{inside}d = 2;\n    }}\n}}\n',
                       f'void\nf(void)\n{{\n    if (x) {{\n{inside}c = 1;\n{inside}d =  2;\n    }}\n}}\n')
        # A string that continues on the next line is not indented.
        self.check('void\nf(void)\n{\n    puts(\n        "a\\\n b");\n}\n',
                   'void\nf(void)\n{\n    if (1) {\n        puts(\n            "a\\\n b");\n    }\n}\n',
                   'void\nf(void)\n{\n    if (1) {\n        puts(\n            "a\\\n b");\n    }\n}\n')

    def test_depth_comes_from_the_tokens(self):
        base = 'void\nf(void)\n{\n    if (1) {\n        a();\n    }\n    b();\n}\n'
        # however the fork laid its braces out
        self.check(base, base.replace(') {', ')\n{'), base)
        self.check('extern "C" {\ntypedef enum {\n    A  = 0\n} e;\n\nint a;\n',
                   'extern "C" {\ntypedef enum { A = 0 } e;\n\nint a;\n',
                   'extern "C" {\ntypedef enum {\n    A  = 0\n} e;\n\nint a;\n')
        # a brace in a directive, an initializer, both branches of an #if
        for added in ('#define OPEN {\n', '    int n[] =\n{\n        1\n    };\n',
                      '#if X\n    while (x) {\n#else\n    while (y) {\n#endif\n    }\n'):
            # the lines after it are at upstream's depth: its indentation
            ours = base.replace('    if', added + '    if').replace('    b()', '  b( )')
            self.check(base, ours, base.replace('    if', added + '    if'))

    def test_macro_is_taken_line_by_line(self):
        base = '#define M(x) do {  \\\n    foo(x);        \\\n    bar(x);        \\\n} while (0)\n'
        self.check(base,
                   '#define M(x) do { \\\n  foo(x); \\\n  bar(x, 1); \\\n} while (0)\n',
                   '#define M(x) do {  \\\n    foo(x);        \\\n  bar(x, 1); \\\n} while (0)\n')

    def test_line_after_a_changed_line(self):
        # its own line in ours: upstream's indentation, our line break
        self.check('int a;\n\n  int  b;\n', 'int x;\nint b;\n', 'int x;\n  int  b;\n')
        # after a line that ours added: our line break
        self.check('int a;\n\n\nlong  b;\n', 'int a;\nchar x;\nlong b;\n', 'int a;\nchar x;\nlong  b;\n')
        # joined to the changed line in ours: left alone
        self.check('int a;\nint  b;\n', 'int x; int b;\n', 'int x; int  b;\n')

    def test_end_of_file(self):
        self.check('int a;\n', 'int a;', 'int a;\n')
        self.check('int a;\n', 'int a; int b;', 'int a; int b;')
        self.check('int a;\n', 'int b;\n\n', 'int b;\n\n')
        # the last line alone does not say which function of ours it ends
        self.check('a b c', 'a x c\n', 'a x c\n')
        ours = ('int\nf(void)\n{\n    return 2;\n}\n\n'
                'int\ng(void)\n{\n    return 3;\n}\n')
        self.check('int\nf(void)\n{\n    return 1;\n}', ours, ours)

    def test_line_above_the_first_line_of_upstream(self):
        for ours in ('/* fork */\n#ifndef A\n#endif\n',
                     'typedef int t;\n#include <a.h>\n'):
            self.check(ours.partition('\n')[2], ours, ours)
        self.check('int a;\n', '\n  int a;\n', 'int a;\n')

    def test_string_is_compared_as_it_is(self):
        ours = 'char *p = "a  b";\n'
        self.check('char *p="a b";\n', ours, ours)

    def test_rewrapped_comment_is_undone(self):
        base = '/* one\n * two */\nint a;\n'
        self.check(base, '/* one * two */\nint a;\n', base)

    def test_changed_comment_is_kept(self):
        ours = '/* three */\nint a;\n'
        self.check('/* one */\nint a;\n', ours, ours)

    def test_bytes_and_line_ends_survive(self):
        base = 'int a;  // \udcff\r\nint b;\r\n'
        self.check(base, 'int a; // \udcff\r\nint b;\r\n', base)
        base = '#define A  \\\r\n    1\r\n'
        self.check(base, '#define A \\\n 1\n', base)

    def test_meaning_sees_what_tokens_do_not(self):
        for one, other in (('#define A (x)\n', '#define A(x)\n'),
                           ('#define A b\nc\n', '#define A b c\n'),
                           ('/* c */ #define A (x)\n', '/* c */ #define A(x)\n'),
                           ('a = b + +c;', 'a = b ++c;'),
                           ('a = b & &c;', 'a = b &&c;'),
                           ('p = L "x";', 'p = L"x";')):
            self.assertNotEqual(meaning(one), meaning(other))
        self.assertEqual(meaning('#define A(x) \\\n  x\n'),
                         meaning('#define  A(x)  \\\n x\n'))


if __name__ == '__main__':
    unittest.main()
