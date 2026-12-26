"""Explicit opt-in. Launch only the isolated interpreter's ipykernel via Cyllene."""

from contextlib import contextmanager
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import uuid


@contextmanager
def isolated(work, name, mode):
    with tempfile.TemporaryDirectory(dir=work) as private:
        root = Path(private)
        spec = root / 'kernels' / name
        spec.mkdir(parents=True)
        (spec / 'kernel.json').write_text(json.dumps({
            'display_name': 'Private N7 test', 'language': 'python', 'interrupt_mode': mode,
            'argv': [sys.executable, '-I', '-B', '-m', 'ipykernel_launcher', '-f',
                     '{connection_file}', '--HistoryManager.hist_file=:memory:'],
        }), encoding='utf-8')
        env = dict(PATH=os.defpath, HOME=private, TMPDIR=private, USER='n7', JUPYTER_PATH=private,
                   LC_ALL='C.UTF-8',
                   IPYTHONDIR=root / 'ipython', JUPYTER_CONFIG_DIR=root / 'config',
                   JUPYTER_DATA_DIR=root / 'data', JUPYTER_RUNTIME_DIR=root / 'runtime',
                   XDG_CONFIG_HOME=root / 'config', XDG_CACHE_HOME=root / 'cache',
                   XDG_DATA_HOME=root / 'data', XDG_RUNTIME_DIR=private)
        yield dict(cwd=root, env=env, check=True, stdin=subprocess.DEVNULL)
        if list(root.rglob('history.sqlite*')) or list(root.glob('cyllene-*')):
            raise RuntimeError('Unexpected on-disk history or leftover connection')


def regression(work, transport, cli, api, editor, comm):
    driver = Path(__file__).resolve().with_name('live.py')
    command = [sys.executable, '-I', '-B', driver, cli, 'python', '--transport', transport]
    with isolated(work, 'python3', 'signal') as options:
        subprocess.run([*command, '--api', api, '--editor', editor], timeout=300, **options)
        subprocess.run([*command, '--comm', comm], timeout=180, **options)


if __name__ == '__main__':
    if not sys.flags.isolated or sys.flags.optimize:
        raise SystemExit('Use make live-n7 or make live-python-isolated with a trusted python3 and ipykernel')
    os.umask(0o077)
    work = Path(__file__).resolve().parents[1] / 'build' / 'n7'
    if work.resolve() != work:
        raise SystemExit('Refusing redirected work directory')
    work.mkdir(parents=True, exist_ok=True)
    if len(sys.argv) == 3 and sys.argv[1] == '--live-python3':
        binary = Path(sys.argv[2]).resolve(strict=True)
        for mode in ('signal', 'message'):
            name = 'cy-n7-' + str(uuid.uuid4())
            with isolated(work, name, mode) as options:
                subprocess.run([binary, name, mode], timeout=45, **options)
    elif len(sys.argv) == 7 and sys.argv[1] == '--regression' and sys.argv[2] in ('tcp', 'ipc'):
        regression(work, sys.argv[2], *(Path(arg).resolve(strict=True) for arg in sys.argv[3:]))
    else:
        raise SystemExit('Use make live-n7 or make live-python-isolated [TRANSPORT=tcp|ipc]')
