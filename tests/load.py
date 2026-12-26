"""Exercise async event delivery or sample client memory with local Python kernels."""

import argparse
import signal
import sqlite3
from contextlib import closing
from pathlib import Path
from statistics import median
from tempfile import TemporaryDirectory

from live import command, timed_out
from probe import memory


def run(args):
    mode = 'soak' if args.soak else 'gui'
    cost = 0 if args.soak else args.work_us
    print(f'{mode}: {args.transport}, {cost} us of simulated work per event', flush=True)
    warm = []
    with TemporaryDirectory() as directory:
        # Concurrent IPython writers can emit SQLite lock diagnostics into stdout.
        # Give each kernel its own database and leave the user's history untouched.
        profile = Path(directory) / 'profile_default'
        profile.mkdir()
        (profile / 'ipython_kernel_config.py').write_text(
            'import os\n'
            'get_config().HistoryManager.hist_file = os.path.join('
            'os.environ["IPYTHONDIR"], str(os.getpid()) + ".sqlite")\n', encoding='utf-8')
        with command(args, mode, str(cost), args.transport, timeout=160, IPYTHONDIR=directory) as proc:
            for line in proc.stdout:
                if not line.startswith('sample '):
                    print(line.rstrip(), flush=True)
                    continue
                _, cell, kernel = line.split()
                uss = memory(proc.pid)[2]
                kernel_uss = memory(kernel)[2]
                fds = len(list(Path(f'/proc/{proc.pid}/fd').iterdir()))
                if int(cell) >= 500:
                    warm.append(uss)
                print(f'{cell:>4} client USS {uss:.3f} MiB; kernel USS {kernel_uss:.2f} MiB; '
                      f'client FDs {fds}', flush=True)
        counts = []
        for path in Path(directory).glob('*.sqlite'):
            with closing(sqlite3.connect(path)) as db:
                counts.append(db.execute('SELECT count(*) FROM history').fetchone()[0])
        assert counts == ([5000] if args.soak else [400] * 4), counts
    if args.soak:
        print(f'Client USS from cell 500: {min(warm):.3f}..{max(warm):.3f} MiB, '
              f'net {(warm[-1] - warm[0]) * 1024:.0f} KiB; first vs last five medians '
              f'{median(warm[:5]):.3f}/{median(warm[-5:]):.3f} MiB')
    print('History, process and file cleanup checks passed')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('binary', help='path to the test-load C executable')
    parser.add_argument('--transport', choices=('tcp', 'ipc'), default='tcp')
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--soak', action='store_true', help='run 5000 requests in a single kernel')
    mode.add_argument('--work-us', type=int, default=200, help='extra callback cost in microseconds')
    args = parser.parse_args()
    if not 0 <= args.work_us <= 1000:
        parser.error('--work-us must be between 0 and 1000')
    signal.signal(signal.SIGALRM, timed_out)
    run(args)


if __name__ == '__main__':
    main()
