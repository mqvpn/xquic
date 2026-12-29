#!/usr/bin/env python3
# Copyright (c) 2026, mp0rta
"""Keep upstream's layout in the files this fork shares with alibaba/xquic.

Where a fork file has a whole line of upstream's, the same tokens with
comments included, write the line as upstream does, and keep upstream's line
breaks between two such lines that follow each other. A line the fork
changed keeps the fork's layout, and the tokens never change. A line inside
a block that the fork moved to another brace depth keeps the indentation the
fork gave it: the script does not indent code. A line that differs only in
layout conflicts at every upstream merge.

  scripts/upstream_layout.py            rewrite src/ and include/
  scripts/upstream_layout.py --check    only report files that would change

The base is the merge base of HEAD and --upstream (default upstream/main):
  git remote add upstream https://github.com/alibaba/xquic.git
  git fetch upstream main
"""
import argparse
import os
import re
import subprocess
import sys
import tempfile

COMMENT = r'/\*.*?\*/|//[^\n]*'
STRING = r'"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\''
TOKEN = re.compile(COMMENT + '|' + STRING + r'|\w+|\\\r?\n|[^\s\w]', re.S)
# Longest match first, as a C preprocessor reads it.
C_TOKEN = re.compile(
    COMMENT + '|(?:u8|[uUL])?(?:' + STRING + r')|\.?\d(?:[eEpP][+-]|[\w.])*|\w+|\\\r?\n'
    r'|\.\.\.|<<=|>>=|->|\+\+|--|<<|>>|[<>=!+\-*/%&|^]=|&&|\|\||##|[^\s\w]',
    re.S)
HUNK = re.compile(r'^@@ -(\d+)(?:,(\d+))? \+(\d+)(?:,(\d+))? @@', re.M)


def split(text, pattern=TOKEN):
    """Return the tokens, the space before each, and the space at the end."""
    tokens, spaces, end = [], [], 0
    for match in pattern.finditer(text):
        spaces.append(text[end:match.start()])
        tokens.append(match[0])
        end = match.end()
    return tokens, spaces, text[end:]


def key(token):
    """A token without its layout: a comment may be wrapped differently.
    A string is compared as it is."""
    if token[0] == '\\':
        return '\\'
    return re.sub(r'\s+', ' ', token) if is_comment(token) else token


def is_comment(token):
    return token[:2] in ('/*', '//')


def meaning(text):
    """What a compiler reads. Unlike a list of tokens, it tells `+ +` from
    `++`, `#define A (x)` from `#define A(x)`, and where a directive ends.
    shortcut: the spaces inside an argument that a macro turns into a string
    are not seen; compare the objects after a large rewrite."""
    out, directive, line_start = [], 0, True
    tokens, spaces, _ = split(text, C_TOKEN)
    for token, space in zip(tokens, spaces):
        newline = '\n' in space
        line_start = line_start or newline
        if directive and newline:
            out.append('end of directive')
            directive = 0
        if is_comment(token):
            # a comment reads as a space, also in front of a directive
            out.append(key(token))
            continue
        if token == '#' and line_start:
            directive = 1
        elif directive:
            directive += 1
            if directive == 2:
                define = token == 'define'
            elif directive == 4 and define and token == '(' and not space:
                out.append('macro parameters')
        line_start = False
        out.append(key(token))
    return out


def aligned(base, ours):
    """Map the index of each unchanged token in ours to its index in base."""
    names = []
    for tokens in (base, ours):
        with tempfile.NamedTemporaryFile('w', delete=False, newline='\n',
                                         encoding='utf-8',
                                         errors='surrogateescape') as f:
            # one token a line: a string can hold a backslash-newline
            f.write(''.join(key(t).encode('unicode_escape').decode('ascii')
                            + '\n' for t in tokens))
        names.append(f.name)
    try:
        run = subprocess.run(
            ['git', 'diff', '--no-index', '--no-ext-diff', '--no-color',
             '--text', '--diff-algorithm=minimal', '--no-indent-heuristic',
             '--inter-hunk-context=0',
             '-U0', *names], capture_output=True)
    finally:
        for name in names:
            os.unlink(name)
    if run.returncode not in (0, 1):
        sys.exit(run.stderr.decode(errors='replace'))

    pairs, i, j = {}, 0, 0
    diff = run.stdout.decode(errors='replace')
    for start_a, len_a, start_b, len_b in HUNK.findall(diff):
        len_a, len_b = int(len_a or 1), int(len_b or 1)
        # An empty side names the line before it.
        a = int(start_a) - (len_a > 0)
        b = int(start_b) - (len_b > 0)
        assert a - i == b - j, 'the diff does not add up'
        pairs.update(zip(range(j, b), range(i, a)))
        i, j = a + len_a, b + len_b
    assert len(base) - i == len(ours) - j, 'the diff does not add up'
    pairs.update(zip(range(j, len(ours)), range(i, len(base))))
    return pairs


def depths(tokens, spaces):
    """Return the brace depth of each token, from the tokens alone. A brace
    in a preprocessor directive does not count, and of a conditional only
    the first branch does, since every branch may open the same block."""
    out, depth, directive, later, line_start = [], 0, 0, [], True
    for token, space in zip(tokens, spaces):
        if '\n' in space:
            line_start, directive = True, 0
        if is_comment(token):
            out.append(depth)
            continue
        counts = not directive and True not in later
        if token == '#' and line_start:
            directive = 1
        elif directive:
            directive += 1
            if directive == 2 and token in ('if', 'ifdef', 'ifndef'):
                later.append(False)
            elif directive == 2 and later and token.startswith('el'):
                later[-1] = True
            elif directive == 2 and later and token == 'endif':
                later.pop()
        elif token == '}' and counts:
            depth -= 1
        line_start = False
        out.append(depth)
        depth += token == '{' and counts and not directive
    return out


def starts_line(tokens, spaces, k):
    """Tell whether a token is the first one of its line; a line of a macro
    ends at its backslash."""
    return not k or '\n' in spaces[k] or tokens[k - 1][:1] == '\\' \
        and tokens[k - 1][-1] == '\n'


def whole_lines(tokens, spaces, pairs):
    """Tell, for each token of base, whether ours has its whole line: every
    token of the line, next to each other."""
    ours_of = {i: j for j, i in pairs.items()}
    out, start = [], 0
    for end in range(1, len(tokens) + 1):
        if end == len(tokens) or starts_line(tokens, spaces, end):
            j = ours_of.get(start)
            whole = j is not None and all(
                ours_of.get(i) == j + i - start for i in range(start, end))
            out += [whole] * (end - start)
            start = end
    return out


def relayout(base, ours):
    """Return ours with base's layout on every line of base that ours has
    whole: its spaces, its indentation if ours starts a line there, and the
    line break before it if ours has the line before it too. Such a line at
    another brace depth in ours keeps the indentation it has in ours."""
    a, space_a, end_a = split(base)
    b, space_b, end_b = split(ours)
    if not a or not b:
        return ours
    pairs = aligned(a, b)
    whole = whole_lines(a, space_a, pairs)
    depth_a, depth_b = depths(a, space_a), depths(b, space_b)
    out = []
    for j, token in enumerate(b):
        i = pairs.get(j)
        if i is None or not whole[i]:
            out += [space_b[j], token]
            continue
        same_depth = depth_a[i] == depth_b[j]
        before = pairs.get(j - 1) == i - 1 if i and j else i == j
        if not starts_line(a, space_a, i):
            space = space_a[i]
        elif not same_depth:
            space = space_b[j]
        elif before and (not i or whole[i - 1]):
            # both lines, in order: upstream's line break too
            space = space_a[i]
        elif starts_line(b, space_b, j):
            # ours breaks the line here in its own way
            indentation = space_b[j].rpartition('\n')[2]
            space = (space_b[j][:len(space_b[j]) - len(indentation)]
                     + space_a[i].rpartition('\n')[2])
        else:
            space = space_b[j]
        out += [space, a[i] if same_depth else token]
    # the end of the file is upstream's on the same terms as a line break
    i, j = len(a) - 1, len(b) - 1
    while not starts_line(a, space_a, i):
        i, j = i - 1, j - 1
    both = pairs.get(j) == i and whole[i] and (
        not i or pairs.get(j - 1) == i - 1 and whole[i - 1])
    out.append(end_a if both else end_b)
    return ''.join(out)


def git(*args):
    run = subprocess.run(['git', *args], capture_output=True)
    if run.returncode:
        sys.exit(run.stderr.decode(errors='replace').strip() + '\n' + __doc__)
    return run.stdout


def main():
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--check', action='store_true')
    parser.add_argument('--upstream', default='upstream/main')
    args = parser.parse_args()

    os.chdir(git('rev-parse', '--show-toplevel').decode().strip())
    base = git('merge-base', 'HEAD', args.upstream).decode().strip()
    names = git('diff', '--name-only', '--diff-filter=M', '-z', base, '--',
                'src/*.c', 'src/*.h', 'include/*.c', 'include/*.h')
    changed = []
    for name in names.decode().split('\0')[:-1]:
        with open(name, 'rb') as f:
            ours = f.read().decode('utf-8', 'surrogateescape')
        theirs = git('show', f'{base}:{name}').decode('utf-8',
                                                      'surrogateescape')
        result = relayout(theirs, ours)
        if result == ours:
            continue
        if meaning(result) != meaning(ours):
            sys.exit(f'{name}: the layout carries meaning here, fix by hand')
        changed.append(name)
        if not args.check:
            with open(name, 'wb') as f:
                f.write(result.encode('utf-8', 'surrogateescape'))

    print(f'base {base[:12]}: {len(changed)} file(s)',
          'differ from upstream in layout only' if args.check else 'rewritten')
    for name in changed:
        print(' ', name)
    if args.check and changed:
        sys.exit('Run scripts/upstream_layout.py and commit the result.')


if __name__ == '__main__':
    main()
