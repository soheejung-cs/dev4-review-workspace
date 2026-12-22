#!/usr/bin/env python3
"""asan_summary.py <dir> [--md <file>] — group AddressSanitizer / UndefinedBehaviorSanitizer reports by place.

<dir> holds the files of one run (ASAN_OPTIONS / UBSAN_OPTIONS log_path=<dir>/asan, <dir>/ubsan; one file per process).
A place is the kind of the report and the first engine frame of its first stack (for UBSan, the reported file:line).
Prints one line per place, the most frequent first; --md also writes a table with one sample report per place.
A report is a candidate, not a defect: each place needs a judgement from the code.
"""
import argparse
import collections
import glob
import os
import re

FRAME = re.compile(r'^\s*#\d+ 0x[0-9a-f]+ (?:in )?(.*)$')
UBSAN = re.compile(r'^(\S+?):(\d+)(?::\d+)?: runtime error: (.*)$')
ASAN = re.compile(r'==\d+==\s*ERROR: AddressSanitizer:? (\S+)')
SKIP = ('libasan', 'libubsan', 'libtsan', '/sanitizer_common/', '__interceptor_', '__asan_', '__ubsan_', 'memory_wrapper.cpp',
        'memory_cwrapper.h', 'lea_heap.c', 'memory_alloc.c', 'libc.so', 'libstdc++')


def place_of(lines, start):
    """first frame of the stack after lines[start] that is not the runtime's or an allocation wrapper's"""
    first = None
    for line in lines[start:start + 60]:
        m = FRAME.match(line)
        if m is None:
            if first is not None and not line.strip():
                break
            continue
        frame = m.group(1).strip()
        first = first or frame
        if not any(s in frame for s in SKIP):
            return frame
    return first or '?'


def shorten(frame):
    frame = re.sub(r'\(.*\) ', ' ', frame)
    return re.sub(r'/\S*/(src/)', r'\1', frame)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('dir')
    ap.add_argument('--md')
    args = ap.parse_args()
    count, sample, procs = collections.Counter(), {}, collections.defaultdict(set)
    files = sorted(f for f in glob.glob(os.path.join(args.dir, '*')) if re.search(r'/(asan|ubsan)\.\d+$', f))
    for path in files:
        with open(path, errors='replace') as f:
            lines = f.read().split('\n')
        for i, line in enumerate(lines):
            m = ASAN.search(line)
            u = UBSAN.match(line)
            if m:
                key = (m.group(1), shorten(place_of(lines, i + 1)))
            elif u:
                # numbers in the message differ per report; the place does not
                key = ('UB: ' + re.sub(r'-?0x[0-9a-f]+|-?\d[\d.e+]*', 'N', u.group(3))[:90],
                       re.sub(r'^/\S*/(src/)', r'\1', u.group(1)) + ':' + u.group(2))
            else:
                continue
            count[key] += 1
            procs[key].add(os.path.basename(path))
            sample.setdefault(key, '\n'.join(lines[i:i + 40]))
    print('%d reports in %d files, %d places' % (sum(count.values()), len(files), len(count)))
    for (kind, place), n in count.most_common():
        print('%6d  %-34s %s' % (n, kind, place))
    if args.md:
        with open(args.md, 'w') as f:
            f.write('| count | kind | place | processes |\n|---|---|---|---|\n')
            for (kind, place), n in count.most_common():
                f.write('| %d | %s | `%s` | %d |\n' % (n, kind.replace('|', '/'), place, len(procs[(kind, place)])))
            for (kind, place), n in count.most_common():
                f.write('\n## %s — `%s`\n```\n%s\n```\n' % (kind, place, sample[(kind, place)]))


if __name__ == '__main__':
    main()
