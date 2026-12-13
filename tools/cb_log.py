#!/usr/bin/env python3
"""CanBridge log tool (stdlib only).

The board pushes candump text in chunks: <repo>/cb-XXXX/boot-NNNNN/SSSSSS.candump
  (12.345678) can1 3AF#B01411001F000000     can1 = heard on CAN1, can2 = heard on CAN2
  # 20.000000 stats can1>2 rx=1234 ...      comment lines start with '#'

  cb_log.py join  <boot-dir> [-o out.candump]   chunks of one boot, in name order, as one file
  cb_log.py split <file> [-o prefix]            prefix.can1.candump + prefix.can2.candump, token
                                                rewritten to can0 (MegaOpen's can_scan.py keeps
                                                only "can0"; megane-can-viewer ignores the token)
  cb_log.py stats <file>...                     per direction and id: count, mean period, first/last
  cb_log.py ids   <file>...                     which ids were heard on which port: count, first time,
                                                mean period, DLCs seen; then the gate of the OEM audit
                                                (MegaOpen docs/oem-audit.md, section 6 step 3): is any of
                                                3AF 3CF 1C1 121 1B1 on this bus. Exit 0 = at least one
                                                is, 2 = none (stop: the cluster dialect is not here)
  cb_log.py selftest
"""
import argparse
import os
import re
import sys
import tempfile
from collections import OrderedDict

# The readers' regex (can_scan.py, megane-can-viewer), anchored by .match().
LINE = re.compile(r'\(([\d.]+)\) (\S+) ([0-9A-Fa-f]+)#([0-9A-Fa-f]*)')
# The cluster dialect's ids, 11-bit (three hex digits in the log).
GATE_IDS = ('3AF', '3CF', '1C1', '121', '1B1')
NOTE = re.compile(r'#\s*(?:[\d.]+\s+)?((?:stats|lost)\b.*)')


def chunk_files(boot_dir):
    names = sorted(n for n in os.listdir(boot_dir) if n.endswith('.candump'))
    return [os.path.join(boot_dir, n) for n in names]


def read_lines(paths):
    for p in paths:
        with open(p, 'r', encoding='ascii', errors='replace', newline='') as f:
            for line in f:
                yield line.rstrip('\r\n')


def join(boot_dir, out):
    """Returns (files, lines). A chunk cut without a final newline still ends its line."""
    paths = chunk_files(boot_dir)
    n = 0
    for line in read_lines(paths):
        out.write(line + '\n')
        n += 1
    return len(paths), n


def split(path, prefix):
    """Frame lines only, one file per interface token, each rewritten to can0."""
    outs, counts = {}, OrderedDict()
    try:
        for line in read_lines([path]):
            m = LINE.match(line)
            if not m:
                continue
            tok = m.group(2)
            if tok not in outs:
                outs[tok] = open('%s.%s.candump' % (prefix, tok), 'w', encoding='ascii', newline='\n')
                counts[tok] = 0
            outs[tok].write('(%s) can0 %s\n' % (m.group(1), line[m.end(2) + 1:]))
            counts[tok] += 1
    finally:
        for f in outs.values():
            f.close()
    return counts


def stats(paths):
    """Returns ({token: {id text: [count, first, last]}}, [stats/lost comment lines])."""
    per, notes = OrderedDict(), []
    for line in read_lines(paths):
        m = LINE.match(line)
        if not m:
            n = NOTE.match(line)
            if n:
                notes.append(line)
            continue
        t = float(m.group(1))
        ids = per.setdefault(m.group(2), {})
        e = ids.get(m.group(3).upper())
        if e is None:
            ids[m.group(3).upper()] = [1, t, t]
        else:
            e[0] += 1
            e[2] = t
    return per, notes


def print_stats(per, notes, out):
    for tok, ids in per.items():
        total = sum(e[0] for e in ids.values())
        t0 = min(e[1] for e in ids.values())
        t1 = max(e[2] for e in ids.values())
        out.write('%s: %d frames, %d ids, %.6f..%.6f s (%.1f fps)\n' % (
            tok, total, len(ids), t0, t1, total / (t1 - t0) if t1 > t0 else 0.0))
        out.write('  %-8s %8s %10s %12s %12s\n' % ('id', 'count', 'period_ms', 'first', 'last'))
        for cid in sorted(ids, key=lambda s: (len(s), s)):
            n, first, last = ids[cid]
            period = '%10.3f' % ((last - first) * 1000.0 / (n - 1)) if n > 1 else '%10s' % '-'
            out.write('  %-8s %8d %s %12.6f %12.6f\n' % (cid, n, period, first, last))
    if notes:
        out.write('comments (%d):\n' % len(notes))
        for n in notes:
            out.write('  %s\n' % n)


def ids(paths):
    """Returns {id text: {token: [count, first, last, set of DLC labels]}}.

    A DLC label is the number of data bytes, or 'R' + the DLC for a remote frame."""
    per = {}
    for line in read_lines(paths):
        m = LINE.match(line)
        if not m:
            continue
        t = float(m.group(1))
        rest = line[m.end(3) + 1:]
        if rest[:1] == 'R':
            dlc = 'R' + (rest[1:2] if rest[1:2].isdigit() else '0')
        else:
            dlc = str(len(m.group(4)) // 2)
        e = per.setdefault(m.group(3).upper(), OrderedDict()).get(m.group(2))
        if e is None:
            per[m.group(3).upper()][m.group(2)] = [1, t, t, {dlc}]
        else:
            e[0] += 1
            e[2] = t
            e[3].add(dlc)
    return per


def gate(per):
    """[(id, {token: count})] for GATE_IDS, in their order; an absent id has {}."""
    return [(g, OrderedDict((tok, e[0]) for tok, e in sorted(per.get(g, {}).items()))) for g in GATE_IDS]


def print_ids(per, out):
    """Returns the exit code: 0 if a gate id is present, 2 if none."""
    out.write('%-8s %-5s %8s %12s %10s  %s\n' % ('id', 'port', 'count', 'first', 'period_ms', 'dlc'))
    for cid in sorted(per, key=lambda s: (len(s), s)):
        for tok in sorted(per[cid]):
            n, first, last, dlcs = per[cid][tok]
            period = '%10.3f' % ((last - first) * 1000.0 / (n - 1)) if n > 1 else '%10s' % '-'
            out.write('%-8s %-5s %8d %12.6f %s  %s\n' % (cid, tok, n, first, period, ','.join(sorted(dlcs))))
    ports = sorted({tok for v in per.values() for tok in v})
    out.write('ports heard: %s\n' % (', '.join(ports) if ports else 'none'))
    out.write('gate (cluster ids %s):\n' % ' '.join(GATE_IDS))
    present = 0
    for g, where in gate(per):
        if where:
            present += 1
            out.write('  %s  present: %s\n' % (g, ', '.join('%s x%d' % kv for kv in where.items())))
        else:
            out.write('  %s  absent\n' % g)
    if present:
        out.write('gate: PASS, %d of %d present\n' % (present, len(GATE_IDS)))
        return 0
    out.write('gate: STOP, none of them is on this bus\n')
    return 2


def selftest():
    with tempfile.TemporaryDirectory() as d:
        boot = os.path.join(d, 'cb-1A2B', 'boot-00012')
        os.makedirs(boot)
        chunks = {
            '000001.candump': '# canbridge 0.1.0 dev cb-1A2B boot 12 chunk 1 rate 500000\n'
                              '(1.000000) can1 3AF#B01411001F000000\n'
                              '(1.000500) can2 1C1#70A3\n'
                              '(1.100000) can1 3AF#B01411001F000001\n',
            # Out of name order on disk, CRLF, and no final newline.
            '000010.candump': '(1.300000) can1 3AF#00\r\n(1.300100) can2 123#R',
            '000002.candump': '(1.200000) can1 3AF#\n'
                              '(1.200100) can1 18DAF110#0102\n'
                              '# 1.250000 stats can1>2 rx=4 fwd=4 lost=0\n'
                              '# 1.260000 lost 12 frames\n'
                              '# (1.270000) can1 3AF#00 quoted, not a frame\n',
            'notes.txt': '(9.000000) can1 7FF#00\n',
        }
        for name, text in chunks.items():
            with open(os.path.join(boot, name), 'w', newline='') as f:
                f.write(text)
        joined = os.path.join(d, 'boot12.candump')
        with open(joined, 'w', encoding='ascii', newline='\n') as f:
            files, lines = join(boot, f)
        assert (files, lines) == (3, 11), (files, lines)
        text = open(joined, newline='').read()
        assert '\r' not in text and text.endswith('123#R\n'), repr(text[-30:])
        times = [float(m.group(1)) for m in map(LINE.match, text.split('\n')) if m]
        assert times == sorted(times) and len(times) == 7, times

        counts = split(joined, os.path.join(d, 'boot12'))
        assert dict(counts) == {'can1': 5, 'can2': 2}, counts
        one = open(os.path.join(d, 'boot12.can1.candump')).read().split('\n')
        two = open(os.path.join(d, 'boot12.can2.candump')).read().split('\n')
        assert one[0] == '(1.000000) can0 3AF#B01411001F000000', one[0]
        assert one[3] == '(1.200100) can0 18DAF110#0102' and one[2] == '(1.200000) can0 3AF#', one
        assert two[:2] == ['(1.000500) can0 1C1#70A3', '(1.300100) can0 123#R'], two
        # can_scan.py: the regex matches and the token is "can0", on every line.
        for line in one[:-1] + two[:-1]:
            assert LINE.match(line).group(2) == 'can0', line

        per, notes = stats([joined])
        assert list(per) == ['can1', 'can2'], list(per)
        n, first, last = per['can1']['3AF']
        assert (n, first, last) == (4, 1.0, 1.3), per['can1']['3AF']
        assert abs((last - first) * 1000 / (n - 1) - 100.0) < 1e-6
        assert per['can1']['18DAF110'][0] == 1 and per['can2']['123'][0] == 1
        assert len(notes) == 2 and 'stats can1>2' in notes[0] and 'lost 12' in notes[1], notes
        print_stats(per, notes, sys.stdout)

        seen = ids([joined])
        assert sorted(seen) == ['123', '18DAF110', '1C1', '3AF'], sorted(seen)
        n, first, last, dlcs = seen['3AF']['can1']
        assert (n, first, last, dlcs) == (4, 1.0, 1.3, {'8', '0', '1'}), seen['3AF']
        assert list(seen['3AF']) == ['can1'] and seen['1C1']['can2'][3] == {'2'}, seen
        assert seen['123']['can2'][3] == {'R0'}, seen['123']
        g = dict(gate(seen))
        assert list(g) == list(GATE_IDS), g
        assert g['3AF'] == {'can1': 4} and g['1C1'] == {'can2': 1} and not g['3CF'] and not g['121'], g
        assert print_ids(seen, sys.stdout) == 0

        # The same id on both ports; a 29-bit id that ends in a gate id is not it;
        # a remote frame with a DLC; none of the gate ids -> 2.
        other = os.path.join(d, 'other.candump')
        with open(other, 'w', newline='\n') as f:
            f.write('# canbridge 0.1.0 dev cb-1A2B boot 13 chunk 0 mode listen rate 500000 unix 0\n'
                    '(2.000000) can1 2E8#910000\n(2.100000) can2 2E8#910000\n(2.200000) can1 2E8#9100\n'
                    '(2.300000) can2 000003AF#00\n(2.400000) can1 5C1#R4\n'
                    '# 2.500000 stats mode listen can1>2 rx=3 fwd=0 lost=0\n')
        seen = ids([other])
        assert seen['2E8']['can1'][:3] == [2, 2.0, 2.2] and seen['2E8']['can1'][3] == {'2', '3'}, seen['2E8']
        assert seen['2E8']['can2'][0] == 1 and seen['5C1']['can1'][3] == {'R4'}, seen
        assert all(not where for _, where in gate(seen)), gate(seen)
        assert print_ids(seen, sys.stdout) == 2
        assert print_ids(ids([os.path.join(boot, 'notes.txt')]), sys.stdout) == 2   # 7FF only
        assert len(stats([other])[1]) == 1    # the "stats mode listen ..." note is still a stats note
    print('selftest OK')


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True)
    p = sub.add_parser('join')
    p.add_argument('boot_dir')
    p.add_argument('-o', '--out', help='default: <boot-dir>.candump')
    p = sub.add_parser('split')
    p.add_argument('file')
    p.add_argument('-o', '--out', help='prefix; default: the file name without .candump')
    p = sub.add_parser('stats')
    p.add_argument('files', nargs='+')
    p = sub.add_parser('ids')
    p.add_argument('files', nargs='+')
    sub.add_parser('selftest')
    a = ap.parse_args()

    if a.cmd == 'join':
        out = a.out or os.path.normpath(a.boot_dir) + '.candump'
        with open(out, 'w', encoding='ascii', errors='replace', newline='\n') as f:
            files, lines = join(a.boot_dir, f)
        print('%s: %d chunks, %d lines' % (out, files, lines))
        return 0 if files else 1
    if a.cmd == 'split':
        prefix = a.out or (a.file[:-8] if a.file.endswith('.candump') else a.file)
        counts = split(a.file, prefix)
        for tok, n in counts.items():
            print('%s.%s.candump: %d frames' % (prefix, tok, n))
        return 0 if counts else 1
    if a.cmd == 'stats':
        print_stats(*stats(a.files), sys.stdout)
        return 0
    if a.cmd == 'ids':
        return print_ids(ids(a.files), sys.stdout)
    selftest()
    return 0


if __name__ == '__main__':
    sys.exit(main())
