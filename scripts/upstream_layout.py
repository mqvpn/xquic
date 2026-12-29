#!/usr/bin/env python3
# Copyright (c) 2026, mp0rta
"""Keep upstream's layout in the files this fork shares with alibaba/xquic.

Where the tokens of a fork file, comments included, are the same as
upstream's, use upstream's spaces and line breaks. The tokens never change.
A line that differs only in layout conflicts at every upstream merge.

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
    COMMENT + '|' + STRING + r'|\.?\d(?:[eEpP][+-]|[\w.])*|\w+|\\\r?\n'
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
    """A token without its layout: a comment may be wrapped differently."""
    return '\\' if token[0] == '\\' else re.sub(r'\s+', ' ', token)


def meaning(text):
    """What a compiler reads. Unlike a list of tokens, it tells `+ +` from
    `++`, `#define A (x)` from `#define A(x)`, and where a directive ends."""
    out, directive = [], 0
    tokens, spaces, _ = split(text, C_TOKEN)
    for i, (token, space) in enumerate(zip(tokens, spaces)):
        newline = i == 0 or '\n' in space
        if directive and newline:
            out.append('end of directive')
            directive = 0
        if token == '#' and newline:
            directive = 1
        elif directive:
            directive += 1
            if (directive == 4 and token == '(' and not space
                    and tokens[i - 2] == 'define'):
                out.append('macro parameters')
        out.append(key(token))
    return out


def aligned(base, ours):
    """Map the index of each unchanged token in ours to its index in base."""
    names = []
    for tokens in (base, ours):
        with tempfile.NamedTemporaryFile('w', delete=False, newline='\n',
                                         encoding='utf-8',
                                         errors='surrogateescape') as f:
            f.write(''.join(key(t) + '\n' for t in tokens))
        names.append(f.name)
    try:
        run = subprocess.run(
            ['git', 'diff', '--no-index', '--no-ext-diff', '--no-color',
             '--text', '--diff-algorithm=minimal', '--no-indent-heuristic',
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


def relayout(base, ours):
    """Return ours with base's layout wherever the tokens are unchanged."""
    a, space_a, end_a = split(base)
    b, space_b, end_b = split(ours)
    if not a or not b:
        return ours
    pairs = aligned(a, b)
    out = []
    for j, token in enumerate(b):
        i = pairs.get(j)
        # The space belongs to upstream if both of its neighbours do.
        both = i is not None and (pairs.get(j - 1) == i - 1 if i and j
                                  else i == j)
        out.append(space_a[i] if both else space_b[j])
        out.append(token if i is None else a[i])
    out.append(end_a if pairs.get(len(b) - 1) == len(a) - 1 else end_b)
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
