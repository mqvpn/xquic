"""Account for both directions separately. Arguments are output directories."""
import csv
from pathlib import Path
import re
from statistics import median
import sys


def counters(file):
    data = file.read_text()
    result = {}
    for dev, size, packets, drops in re.findall(
            r'qdisc netem .*? dev ([cs][12]) .*?\n Sent (\d+) bytes (\d+) pkt \(dropped (\d+)', data):
        result[dev+'bytes'] = int(size)
        result[dev+'packets'] = int(packets)
        result[dev+'drops'] = int(drops)
    udp = re.findall(r'^Udp: (\d+ .*)$', data, re.M)
    if len(result) != 12 or len(udp) != 2:
        raise ValueError(file)
    for side, line in zip('cs', udp):
        fields = line.split()
        result[side+'RcvbufErrors'] = int(fields[4])
        result[side+'SndbufErrors'] = int(fields[5])
    return result


def extract(path):
    with (path/'completion.csv').open() as f:
        completion = {(seed, cc): int(ok) for seed, cc, ok in csv.reader(f)}
    with (path/'runs.csv').open() as f:
        for row in csv.DictReader(f):
            key = row['seed'], row['cc']
            prefix = '-'.join(key)
            if not completion[key]:
                print('incomplete', path, prefix, file=sys.stderr)
                continue
            before = counters(path/(prefix+'.before'))
            after = counters(path/(prefix+'.after'))
            diff = {k: after[k]-v for k, v in before.items()}
            if min(diff.values()) < 0:
                raise ValueError(prefix)
            client = (path/(prefix+'.client')).read_text(errors='replace')
            server = (path/(prefix+'.server')).read_text(errors='replace')
            counts = re.search(r'send_count:(\d+), lost_count:(\d+)', server)
            info = re.search(r'mp_state:3, .*stream_info:([^\n]+)', client)[1]
            paths = {pid: tuple(map(int, (tx, rx, srtt))) for pid, tx, rx, srtt in
                     re.findall(r'#(\d+)-\d+-\d+-(\d+)-(\d+)-(\d+)(?:-\d+)?(?=#|$)', info)}
            a, b = paths['0'], paths['1']
            yield dict(block=int(key[0]), cc=key[1], strict=int(all(a[:2]+b[:2])), original=int(row['valid']),
                       Mbps=int(row['bytes'])*8/int(row['us']),
                       client_loss=100*int(row['lost'])/int(row['sent']),
                       server_loss=100*int(counts[2])/int(counts[1]),
                       A_ms=a[2]/1000, B_ms=b[2]/1000,
                       B_tx_pct=100*b[0]/(a[0]+b[0]), B_rx_pct=100*b[1]/(a[1]+b[1]),
                       retx=int(row['retx']), cpu_s=float(row['cpu_s']),
                       rss_KiB=int(row['rss_KiB']),
                       drops=sum(v for k, v in diff.items() if k.endswith('drops')), **diff)


rows = [row for arg in sys.argv[1:] for row in extract(Path(arg))]
index = {(r['block'], r['cc']): r for r in rows}
if len(index) != len(rows):
    sys.exit('duplicate block, pass directories for one scenario at a time')
writer = csv.DictWriter(sys.stdout, fieldnames=list(rows[0]))
writer.writeheader()
writer.writerows(rows)
for cc in sorted({r['cc'] for r in rows}):
    group = [r for r in rows if r['cc'] == cc]
    print(cc, 'strict/completed', sum(r['strict'] for r in group), len(group), file=sys.stderr)
    for k in list(rows[0])[4:]:
        vals = [r[k] for r in group]
        print(f'{k} {median(vals):.4f} [{min(vals):.4f}, {max(vals):.4f}]', file=sys.stderr)
for ref in ('bbr2+', 'bbr3'):
    pairs = [(r, index[r['block'], ref]) for r in rows if r['cc'] == 'bbr3-delay'
             and (r['block'], ref) in index]
    if pairs:
        print('delay minus', ref, 'median difference and lower count', file=sys.stderr)
        for k in ('Mbps', 'client_loss', 'server_loss', 'A_ms', 'B_ms', 'cpu_s', 'drops'):
            d = [a[k]-b[k] for a, b in pairs]
            print(f'{k} {median(d):.4f} {sum(x < 0 for x in d)}/{len(d)}', file=sys.stderr)
