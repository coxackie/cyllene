"""Check a trusted local kernel against the same CLI contract, regardless of language."""

import argparse
import json
import signal
from pathlib import Path
from statistics import median
from time import monotonic

from live import Cell, command, timed_out


WARMUP = 5
REQUESTS = 100
ROUNDS = 4


def memory(pid):
    # A snapshot of the client alone; the kernel is a separate process.
    lines = Path(f"/proc/{pid}/smaps_rollup").read_text().splitlines()
    fields = ('Rss:', 'Pss:', 'Private_Clean:', 'Private_Dirty:')
    sizes = {line.split(':')[0]: int(line.split()[1]) for line in lines if line.startswith(fields)}
    private = sizes['Private_Clean'] + sizes['Private_Dirty']
    return sizes['Rss'] / 1024, sizes['Pss'] / 1024, private / 1024


def validate(cell, expected):
    states = [event['execution_state'] for event in cell.events['status']]
    if states != ['busy', 'idle'] or cell.one('execute_reply')['status'] != 'ok' or cell.events.get('error'):
        raise ValueError(f"expected clean execution, got states {states} and events {list(cell.events)}")
    for kind in ('execute_result', 'display_data'):
        for event in cell.events.get(kind, []):
            plain = event['data'].get('text/plain')
            if isinstance(plain, str) and plain.strip() == expected:
                return kind
    if cell.events.get('stream') and cell.stream('stdout').strip() == expected:
        return 'stream'
    raise ValueError(f"expected {expected!r} in text/plain or stdout; got events {list(cell.events)}")


def trial(cli, args):
    count = WARMUP + REQUESTS if args.benchmark else 1
    code = ['--code', args.code] * count
    session = current = None
    completed = set()
    outputs = set()
    start = monotonic()
    with command(cli, 'run', args.kernel, *code, grace=2) as proc:
        for line in proc.stdout:
            event = json.loads(line)
            request = event['request']
            if session is None:
                session = event['session']
            if not session or session != event['session'] or not request or request in completed:
                raise ValueError('missing, stale or reused session/request ID')
            if current is None:
                current = request
                cell = Cell(session)
            if request != current:
                raise ValueError('new request before both idle and reply')
            kind, content = event['type'], event['content']
            cell.events[kind].append(content)
            if kind == 'status':
                cell.states[content['execution_state']] = monotonic()
            if 'idle' not in cell.states or not cell.events.get('execute_reply'):
                continue
            end = monotonic()
            outputs.add(validate(cell, args.expect))
            completed.add(current)
            current = None
            if len(completed) == 1:
                first_ms = (end - start) * 1000
                if args.benchmark:
                    rss, pss, uss = memory(proc.pid)
            if len(completed) == WARMUP:
                warm = end
    if current is not None or len(completed) != count:
        raise ValueError(f'expected {count} complete requests, got {len(completed)}')
    if args.benchmark:
        return first_ms, (end - warm) * 1000 / REQUESTS, rss, pss, uss
    print(f'{cli.binary}: {args.kernel} passed ({", ".join(sorted(outputs))})')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('kernel', help='exact ID from the client list command')
    parser.add_argument('code', help='trusted, repeatable code that produces a simple result')
    parser.add_argument('expect', help='exact text/plain or stdout, ignoring surrounding whitespace')
    parser.add_argument('clients', nargs='+', help='Cyllene or Ersa CLI paths')
    parser.add_argument('--benchmark', action='store_true',
                        help=f'run {ROUNDS} fresh sessions of {WARMUP + REQUESTS} cells per client')
    args = parser.parse_args()
    signal.signal(signal.SIGALRM, timed_out)
    clients = [argparse.Namespace(binary=path, transport=None) for path in args.clients]
    for cli in clients:
        with command(cli, 'list', timeout=10) as proc:
            ids = {line.split('\t', 1)[0] for line in proc.stdout}
        if args.kernel not in ids:
            parser.error(f'{cli.binary}: no such kernel: {args.kernel}')
    samples = {cli.binary: [] for cli in clients}
    for _ in range(ROUNDS if args.benchmark else 1):
        for cli in clients:
            samples[cli.binary].append(trial(cli, args))
        clients = clients[1:] + clients[:1]
    if args.benchmark:
        print(f'{args.kernel}: medians, {ROUNDS} sessions/client, {REQUESTS} warm requests/session')
        for path, rows in samples.items():
            first, warm, rss, pss, uss = map(median, zip(*rows))
            print(f'{path}: first {first:.1f} ms, warm {warm:.3f} ms, '
                  f'RSS {rss:.2f} MiB, PSS {pss:.2f} MiB, USS {uss:.2f} MiB')


if __name__ == '__main__':
    main()
