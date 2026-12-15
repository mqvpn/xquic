"""Run inside a private network namespace or use bbr_netns.sh."""
import csv
import itertools
import threading
import os
from pathlib import Path
import random
import re
import subprocess as sp
import sys
import tempfile
import time

build, out = map(Path.resolve, map(Path, sys.argv[1:3]))
out.mkdir(parents=True, exist_ok=False)
peer = os.getenv('XQC_PEER_PID')
target = '10.99.0.1' if peer else '127.0.0.1'
server_prefix = ['nsenter', '-t', peer, '-n'] if peer else []
bind = ['-a', target] if peer else []
if not peer:
    if len(sp.check_output(['ip','-o','link']).splitlines()) != 1:
        sys.exit('requires an isolated loopback namespace')
    sp.run(['ip', 'link', 'set', 'lo', 'up'], check=True)
    profile = os.getenv('NETEM', 'delay 5ms rate 100mbit limit 200').split()
    sp.run(['tc', 'qdisc', 'add', 'dev', 'lo', 'root', 'netem', *profile], check=True)
with (out/'env').open('w') as f:
    for cmd in ['git rev-parse HEAD', 'uname -a', 'lscpu', 'ip link', 'tc -s qdisc',
                'sysctl net.core.rmem_max net.core.wmem_max', 'ethtool -k lo']:
        sp.run(cmd.split(), stdout=f, stderr=f)
    f.write((build/'CMakeCache.txt').read_text())
size = int(os.getenv('SIZE', '5000000'))
trace = os.getenv('TRACE') == '1'
mp = os.getenv('MP') == '1'
interfaces = ['-i', 'lo', '-i', 'lo'] if mp else []
if peer:
    interfaces = ['-i', 'c1', '-i', 'c2']

def snapshot(dest):
    with dest.open('w') as stats:
        for ns in ([], server_prefix):
            sp.run(ns + ['tc','-s','qdisc','show'], stdout=stats, check=True)
            sp.run(ns + ['cat','/proc/net/snmp'], stdout=stats, check=True)

def sample_links(prefix, stop):
    start = time.monotonic()
    with Path(str(prefix)+'.links').open('w') as dest:
        print('seconds,dev,rx_bytes,tx_bytes', file=dest)
        while True:
            elapsed = time.monotonic() - start
            for line in Path('/proc/net/dev').read_text().splitlines():
                parts = line.split()
                if parts[0] in ('c1:', 'c2:'):
                    print(f'{elapsed:.6f},{parts[0][:-1]},{parts[1]},{parts[9]}', file=dest)
            if stop.wait(.25):
                break

with (out/'env').open('a') as f:
    print(f'MP={int(mp)} TRACE={int(trace)} SIZE={size}', file=f)
with (out/'runs.csv').open('w') as f:
    w = csv.writer(f)
    w.writerow('seed cc bytes us Mbps srtt_us lost sent retx cpu_s rss_KiB valid'.split())
    start = int(os.getenv('FIRST_BLOCK', '0')) if peer else 0
    for seed in range(start, start + int(os.getenv('REPEATS', '5'))):
        order = sys.argv[3:].copy()
        if peer:
            order = list(itertools.permutations(order))[seed % 6]
        else:
            random.Random(seed).shuffle(order)
        for cc in order:
            prefix = out/f'{seed}-{cc}'
            if peer:
                snapshot(Path(str(prefix)+'.before'))
            args = ['-C', '-c', cc, '-l', 'd' if trace else 'e']
            if mp:
                args.append('-M')
            with tempfile.TemporaryDirectory() as tmp, open(str(prefix)+'.server','w') as log:
                for ext in ['key','crt']:
                    (Path(tmp)/('server.'+ext)).symlink_to(build/('server.'+ext))
                server = sp.Popen(server_prefix + ['stdbuf','-oL',build/'tests/test_server', '-e', *bind, *args],
                                  cwd=tmp, stdout=log, stderr=sp.STDOUT)
                probes = []
                try:
                    time.sleep(.12)
                    if peer and os.getenv('PROBE_RTT') == '1':
                        for dev in ('c1', 'c2'):
                            with Path(str(prefix)+'.'+dev+'.ping').open('w') as logfile:
                                probes.append(sp.Popen(['ping','-n','-D','-i','0.05','-I',dev,target],
                                                       stdout=logfile, stderr=sp.STDOUT))
                        Path(str(prefix)+'.start').write_text(str(time.time()))
                    if peer:
                        stop = threading.Event()
                        sampler = threading.Thread(target=sample_links, args=(prefix, stop), daemon=True)
                        sampler.start()
                    c = sp.run(['/usr/bin/time','-f','cost %U %S %M','timeout','120',
                                build/'tests/test_client','-a',target,'-1','-E',
                                '-t','1','-s',str(size),*args,*interfaces], cwd=tmp, text=True,
                               stdout=sp.PIPE, stderr=sp.STDOUT, errors='replace')
                finally:
                    for probe_process in probes:
                        probe_process.terminate()
                        probe_process.wait()
                    server.terminate()
                    if peer:
                        stop.set()
                        sampler.join()
                    server.wait()
                if trace:
                    for side in ['clog','slog']:
                        with (Path(tmp)/side).open(errors='replace') as src, open(
                                str(prefix)+'.'+side,'w') as dest:
                            for line in src:
                                if any(k in line for k in ('|bbr3','|bbr on ack|','|wlb|','|persistent_congestion|reset_rtt|',
                                                               '|xqc_minrtt_scheduler_get_path|best path:')):
                                    dest.write(line)
            if peer:
                snapshot(Path(str(prefix)+'.after'))
            with Path(str(prefix)+'.qdisc').open('w') as stats:
                sp.run(['tc','-s','qdisc','show','dev','lo'], stdout=stats, check=True)
            s = c.stdout
            Path(str(prefix)+'.client').write_text(s)
            def number(pattern):
                m = re.search(pattern, s)
                return int(m[1]) if m else 0
            us = number(r'request_time:(\d+)')
            cost = re.search(r'cost ([\d.]+) ([\d.]+) (\d+)',s)
            flags = 'congestion control flags: '+{'bbr2+':'3','bbr3-delay':'100'}.get(cc, '0')
            code = {'bbr3-delay':'D', 'bbr3':'3', 'bbr2+':'B', 'B':'B', 'b':'b', 'c':'c'}[cc]
            valid = (c.returncode == 0 and 'pass:1' in s and us > 0 and
                     number(r'response_size:(\d+)') == size and all(
                         flags in x and f'cong_ctl : {code}: {cc}: plus?' in x
                         for x in (s, Path(log.name).read_text(errors='replace'))))
            if mp:
                # Request and connection summaries encode mp_state differently.
                info = re.search(r'mp_state:3, .*stream_info:([^\n]+)', s)
                # stream_info trims whole fields, including the trailing app_status.
                paths = re.findall(r'#(\d+)-\d+-\d+-(\d+)-(\d+)-\d+(?:-\d+)?(?=#|$)', info[1] if info else '')
                if peer:
                    with (out/'completion.csv').open('a') as completed:
                        print(seed, cc, int(valid and info is not None), sep=',', file=completed)
                valid = bool(valid and {pid for pid, tx, rx in paths
                                        if int(tx) and int(rx)} == {'0', '1'})
            if trace:
                for side in ['clog', 'slog']:
                    data = Path(str(prefix)+'.'+side).read_text()
                    valid = valid and '|xqc_minrtt_scheduler_get_path|best path:' in data and '|wlb|' not in data
            w.writerow([seed, cc, size, us, size*8/us if valid else '',
                        number(r'srtt:(\d+)'), number(r'lost_count:(\d+)'),
                        number(r'send_count:(\d+)'), number(r'retx:(\d+)'),
                        float(cost[1])+float(cost[2]) if cost else '',
                        cost[3] if cost else '', int(valid)])
            f.flush()
