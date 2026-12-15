# Copyright (c) 2026, mp0rta
"""Check test endpoint flags and H3 echo with BBR3 enabled and disabled."""
import os
from pathlib import Path
import socket
import subprocess as sp
import sys
import tempfile
import time

on, off = (Path(path).resolve() for path in sys.argv[1:])
presets = {
    'bbr3': '0', 'bbr3-delay': '100', 'bbr3-startup': '2000',
    'bbr3-up': '4000', 'bbr3-rapid': '8000', 'bbr3-delay-rapid': '8100',
    'bbr3-hystart': '300', 'bbr3-feedback': '500', 'bbr3-resume': '900',
    'bbr3-ranges': '1100', 'bbr3-all': '1f00',
}
with tempfile.TemporaryDirectory() as tmp:
    os.environ['GCOV_PREFIX'] = tmp
    for side in ('test_client', 'test_server'):
        for build, names in ((on, ['bbr3-unknown']), (off, presets)):
            for cc in names:
                r = sp.run([build/'tests'/side, '-c', cc], cwd=tmp,
                           capture_output=True, timeout=3)
                assert r.returncode == (255 if cc == 'bbr3' else 1), (side, cc, r)
                if cc != 'bbr3':
                    assert b'Unsupported BBR3 option' in r.stderr, r

    for ext in ('key', 'crt'):
        name = 'server.' + ext
        (Path(tmp)/name).symlink_to(on/name)
    for cc, mask in presets.items():
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
            sock.bind(('127.0.0.1', 0))
            port = str(sock.getsockname()[1])
        args = ['-a', '127.0.0.1', '-p', port, '-C', '-l', 'e']
        with tempfile.TemporaryFile(mode='w+') as log:
            server = sp.Popen(['stdbuf', '-oL', on/'tests/test_server', '-e',
                               *args, '-c', cc], cwd=tmp, stdout=log, stderr=sp.STDOUT)
            try:
                time.sleep(.15)
                assert server.poll() is None
                c = sp.run([on/'tests/test_client', *args, '-1', '-E', '-t', '1',
                            '-s', '65536', '-c', cc], cwd=tmp, timeout=8,
                           stdout=sp.PIPE, stderr=sp.STDOUT, text=True, errors='replace')
            finally:
                server.terminate()
                server.wait(timeout=3)
            log.seek(0)
            assert c.returncode == 0 and 'pass:1' in c.stdout and 'response_size:65536' in c.stdout, c.stdout
            for output in (c.stdout, log.read()):
                assert 'congestion control flags: ' + mask in output.splitlines(), output
            print(cc, mask, 'PASS')
