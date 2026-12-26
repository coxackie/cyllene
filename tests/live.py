"""Run the selected live kernel checks using the default or an explicit transport."""

import argparse
import json
import os
import signal
import subprocess
import sys
from collections import defaultdict
from contextlib import contextmanager, suppress
from pathlib import Path
from tempfile import TemporaryDirectory, TemporaryFile
from time import monotonic, sleep



def timed_out(signum, frame):
    raise TimeoutError("timed out waiting for kernel client")


def session_members(sid):
    # Only inspect the private session. Never signal a scanned PID.
    for entry in Path("/proc").glob("[0-9]*"):
        pid = int(entry.name)
        with suppress(ProcessLookupError, PermissionError):
            if os.getsid(pid) == sid:
                yield pid


def cleanup(proc, grace):
    if proc.poll() is None:
        proc.terminate()
        with suppress(subprocess.TimeoutExpired):
            proc.wait(timeout=7)

    if proc.poll() is None:
        proc.kill()
        proc.wait(timeout=5)
    deadline = monotonic() + grace
    while True:
        remaining = list(session_members(proc.pid))
        if not remaining or monotonic() >= deadline:
            return remaining
        sleep(0.05)


class ClientProcess:
    """The client PID, text pipe and controls available inside a live trial."""

    def __init__(self, proc: subprocess.Popen[str]):
        assert proc.stdout is not None
        self.pid = proc.pid
        self.stdout = proc.stdout
        self.wait = proc.wait
        self.send_signal = proc.send_signal
        self.terminate = proc.terminate


@contextmanager
def command(cli, *args, status=0, timeout=90, stderr_lines=(), binary=None, grace=0, **env):
    if args[0] in ("run", "info") and cli.transport:
        args = (args[0], f"--{cli.transport}", *args[1:])
    # Keep stderr off the pipe so diagnostics cannot block live stdout reads.
    with TemporaryDirectory() as tmp, TemporaryFile() as err:
        proc = subprocess.Popen(
            [binary or cli.binary, *args], env=dict(os.environ, TMPDIR=tmp, **env),
            stdout=subprocess.PIPE, stderr=err, encoding="utf-8", start_new_session=True,
        )
        try:
            signal.alarm(timeout)  # Covers partial JSON lines as well as process exit.
            client = ClientProcess(proc)
            with client.stdout:
                yield client
                proc.wait()
        finally:
            signal.alarm(0)
            leaked = cleanup(proc, grace)
        err.seek(0)
        stderr = err.read().decode(errors="replace")
        assert proc.returncode == status, (args, proc.returncode, stderr)
        assert "To connect another client to this kernel" not in stderr, stderr
        assert "Starting kernel event loops." not in stderr, stderr
        if cli.transport == "ipc":
            assert "Kernel is running over TCP" not in stderr, stderr
        if not stderr_lines:
            assert "Error: " not in stderr, stderr
        for line in stderr_lines:
            assert stderr.splitlines().count(line) == 1, stderr
        if status == 130:
            assert "Traceback" not in stderr, stderr
        assert not leaked, f"leftover processes: {leaked}"
        for prefix in ("cyllene-", "ersa-"):
            leftovers = list(Path(tmp).glob(prefix + "*"))
            assert not leftovers, leftovers


class Cell:
    def __init__(self, session):
        self.session = session
        self.events = defaultdict(list)
        self.states = {}

    def interrupted(self, exception=None):
        elapsed = self.states["idle"] - self.states["busy"]
        assert 0 <= elapsed < 6, f"interrupt took {elapsed:.2f}s"
        if exception is not None:
            error = self.one("error")
            # IJulia may wrap InterruptException in LoadError.
            assert exception in (error["ename"], error.get("evalue", "").rstrip(":")), error
        assert not self.events["execute_result"]

    def one(self, kind):
        messages = self.events[kind]
        assert len(messages) == 1, (kind, len(messages), list(self.events))
        return messages[0]

    def stream(self, name):
        return "".join(e["text"] for e in self.events["stream"] if e["name"] == name)

    def plain(self):
        return self.one("execute_result")["data"]["text/plain"]


def run(cli, kernel, args, expected, **options):
    requests = {}
    status = int(any(s != "ok" for s in expected))
    with command(cli, "run", kernel, *args, status=status, **options) as proc:
        for event in map(json.loads, proc.stdout):
            key = event["session"], event["request"]
            if key not in requests:
                requests[key] = Cell(event["session"])
            cell = requests[key]
            cell.events[event["type"]].append(event["content"])
            if event["type"] == "status":
                cell.states[event["content"]["execution_state"]] = monotonic()

    cells = list(requests.values())
    statuses = [cell.one("execute_reply")["status"] for cell in cells]
    assert statuses == expected, (kernel, statuses, expected)
    for cell in cells:
        states = [s["execution_state"] for s in cell.events["status"]]
        assert states == ["busy", "idle"], states
    if "--restart" not in args:
        assert len({c.session for c in cells}) == 1
    return cells


def python_outputs(cli):
    verify = ("from ipykernel.kernelapp import IPKernelApp; "
              f"assert IPKernelApp.instance().transport == {cli.transport or 'tcp'!r}; ")
    cells = run(cli, "python3", [
        verify + "1 + 1", "x = 41", "x + 1",
        "import sys; print('out'); print('α' + chr(0) + 'β'); print('err', file=sys.stderr)",
        "from IPython.display import display; "
        "display({'text/plain':'plain','text/html':'<b>rich</b>'}, raw=True)",
        "import os; print(sys.executable); os.getpid()",
        "--restart", verify + "'x' in globals()", "import os; os.getpid()",
    ], ["ok"] * 8)
    first, _, answer, streams, rich, before, reset, after = cells
    assert (first.plain(), answer.plain(), reset.plain()) == ("2", "42", "False")
    assert answer.one("execute_result")["execution_count"] == 3
    assert reset.one("execute_result")["execution_count"] == 1
    assert streams.stream("stdout") == "out\nα\x00β\n"
    assert streams.stream("stderr") == "err\n"
    assert rich.one("display_data")["data"] == {"text/plain": "plain", "text/html": "<b>rich</b>"}
    assert [c.session for c in cells] == [before.session] * 6 + [after.session] * 2
    assert before.session != after.session
    pids = {int(before.plain()), int(after.plain())}
    assert len(pids) == 2
    for pid in pids:
        assert not Path(f"/proc/{pid}").exists(), pid
    interpreter = before.stream("stdout").strip()
    assert interpreter, "missing sys.executable from python3"
    return interpreter


def python_plain(cli):
    with command(cli, "run", "python3", "--plain",
                 "6 * 7", "import sys; print('out', end=''); print('err', file=sys.stderr)",
                 r"print('α' + chr(0) + 'β', r'\u0000')",
                 "from IPython.display import display; "
                 "display({'text/plain':'plain', 'text/html':'<b>rich</b>'}, raw=True); "
                 "display({'text/html':'<i>only</i>'}, raw=True)",
                 "1 / 0", "plain = 7", "--code", "--plain",
                 "--restart", "'plain' in globals()", status=1,
                 stderr_lines=("err", "ZeroDivisionError: division by zero")) as proc:
        output = proc.stdout.read()
    assert output == "42\noutα␀β \\u0000\nplain\n7\nFalse\n", repr(output)

    with command(cli, "run", "--plain", "python3", "--interrupt-after-ms", "400",
                 "import time; time.sleep(60)", "6 * 7", status=1, timeout=30,
                 stderr_lines=("KeyboardInterrupt",)) as proc:
        assert proc.stdout.read() == "42\n"


def python_recovery(cli, kernel, **env):
    error, recovered, interrupted, last = run(cli, kernel, [
        "1 / 0", "import os, time; pid = os.getpid(); x = 41; x + 1",
        "--interrupt-after-ms", "400", "time.sleep(15); x = 0",
        "time.sleep(0.6); assert os.getpid() == pid; x + 1",  # No stale timer.
    ], ["error", "ok", "error", "ok"], timeout=30, **env)
    failure = error.one("error")
    assert failure["ename"] == "ZeroDivisionError"
    assert isinstance(failure["traceback"], list) and failure["traceback"]
    interrupted.interrupted("KeyboardInterrupt")
    assert recovered.plain() == last.plain() == "42"


def python_sigint(cli):
    code = "import os, time; print(os.getpid(), flush=True); time.sleep(60)"
    stdout = ""
    running = None
    with command(cli, "run", "python3", code, "1 + 1", status=130, timeout=30) as proc:
        for event in map(json.loads, proc.stdout):
            key = event["session"], event["request"]
            if running is not None:
                assert key == running, "continued to the next cell after SIGINT"
            elif event["type"] == "stream" and event["content"]["name"] == "stdout":
                stdout += event["content"]["text"]
                if "\n" in stdout:
                    running = key
                    proc.send_signal(signal.SIGINT)
                    signal.alarm(10)
    assert running is not None, "missing kernel PID before SIGINT"
    pid = int(stdout)
    assert not Path(f"/proc/{pid}").exists(), pid


def python_burst(cli):
    # A kernel may split or coalesce writes. Check the bytes, not frame boundaries.
    burst, next_cell = run(cli, "python3", [
        "for i in range(128): print(f'{i:03d}' + 'x' * 16380, flush=True)",
        "6 * 7",
    ], ["ok", "ok"], timeout=30)
    text = burst.stream("stdout")
    assert len(text) == 2 * 1024 * 1024, len(text)
    for i in range(128):
        assert text[i * 16384:(i + 1) * 16384] == f"{i:03d}" + "x" * 16380 + "\n", i
    assert not next_cell.events["stream"] and next_cell.plain() == "42"


def python_backpressure(cli):
    code = "import time; print('x' * 1000000, flush=True); time.sleep(60)"
    with command(cli, "run", "python3", code, status=143, timeout=30) as proc:
        # Stop consuming a large stream mid-event. Shutdown must not need a reader.
        assert len(proc.stdout.read(16384)) == 16384
        assert os.getsid(proc.pid) == proc.pid != os.getsid(0), "expected a private client session"
        proc.terminate()
        proc.wait(timeout=10)


def kernel_info(cli, kernel, *, grace=0):
    with command(cli, "info", kernel, grace=grace) as proc:
        info = json.load(proc.stdout)
    assert info["status"] == "ok"
    assert info["protocol_version"] and info["implementation"]
    assert info["language_info"]["name"]


def editor(cli, kernel, *, grace=0):
    if cli.editor:
        with command(cli, cli.transport or "tcp", kernel, binary=cli.editor,
                     timeout=150, grace=grace) as proc:
            proc.stdout.read()
        print(f"C API: {kernel} editor checks passed")


def python(cli):
    kernel_info(cli, "python3")
    editor(cli, "python3")
    interpreter = python_outputs(cli)
    python_plain(cli)
    python_recovery(cli, "python3")
    python_sigint(cli)
    python_burst(cli)
    python_backpressure(cli)
    with TemporaryDirectory() as data:
        spec = Path(data) / "kernels" / "python-message"
        spec.mkdir(parents=True)
        argv = [interpreter, "-m", "ipykernel_launcher", "-f", "{connection_file}"]
        if sys.flags.isolated:
            # Keep the temporary message-mode spec as isolated as the primary one.
            argv[1:1] = ["-I", "-B"]
            argv.append("--HistoryManager.hist_file=:memory:")
        (spec / "kernel.json").write_text(json.dumps({
            "argv": argv,
            "language": "python", "display_name": "Python (message)", "interrupt_mode": "message",
        }), encoding="utf-8")
        python_recovery(cli, spec.name, JUPYTER_PATH=data)


def kernel_for(cli, language):
    with command(cli, "list", timeout=10) as proc:
        listing = [line.rstrip("\n").split("\t") for line in proc.stdout]
    kernel = next((k for k, _, lang in listing if lang.lower() == language), None)
    assert kernel, f"no kernel listed for {language}"
    return kernel


def wolfram(cli):
    if cli.transport == "ipc":
        raise SystemExit("The Lysithea suite requires TCP")
    for comm in Path("/proc").glob("[0-9]*/comm"):
        with suppress(OSError):
            if comm.read_text().strip() in ("WolframKernel", "MathKernel"):
                raise SystemExit("Another Wolfram kernel is active; skipping the licensed test")
    kernel = "lysithea"
    editor(cli, kernel, grace=2)
    kernel_info(cli, kernel, grace=2)
    # Lysithea reports recoverable messages on stderr with a successful shell reply.
    args = ["cylleneTest = 41; $ProcessID", "--interrupt-after-ms", "400",
            "Pause[15]; cylleneTest = 0;", "cylleneTest + 1",
            "--interrupt-after-ms", "400", "TimeConstrained[While[True, Null], 15]\ncylleneTest = 0;",
            "$ProcessID", "Print[123]", "1/0;", "cylleneTest + 1",
            "TeXForm[x^2]", "Image[{{0., 1.}, {1., 0.}}]", "--restart", "ValueQ[cylleneTest]"]
    # The WSTP launcher can exit just before the Engine finishes closing its link.
    cells = run(cli, kernel, args, ["ok", "error", "ok", "error"] + ["ok"] * 7, timeout=150, grace=2)
    assigned, paused, answer, loop, pid, printed, message, recovered, tex, image, reset = cells
    assert all(cell.session == assigned.session for cell in cells[:-1])
    for cell in (paused, loop):
        cell.interrupted("KeyboardInterrupt")
    assert assigned.plain().isdigit() and assigned.plain() == pid.plain()
    assert answer.plain() == recovered.plain() == "42"
    assert printed.stream("stdout").strip() == "123"
    assert "Power::infy" in message.stream("stderr")
    assert not message.events["error"]
    assert "x" in tex.one("execute_result")["data"]["text/latex"]
    assert image.one("execute_result")["data"]["image/png"].startswith("iVBORw0KGgo")
    assert reset.session != assigned.session and reset.plain() == "False"


def smoke(cli, language):
    kernel = kernel_for(cli, language)
    kernel_info(cli, kernel)
    if language == "julia":
        output, error = 'println("hello")', 'error("deliberate")'
        setup, wait, pid = "x = 41; sleep(0.01); getpid()", "sleep(15); x = 0", "getpid()"
        status, exception = "error", "InterruptException"
    else:
        output, error = 'cat("hello")', 'stop("deliberate")'
        setup, wait, pid = "x <- 41; Sys.getpid()", "Sys.sleep(15); x <- 0", "Sys.getpid()"
        # IRkernel sends a shell abort and idle without a separate IOPub error.
        status, exception = "abort", None
    with command(cli, "run", kernel, "--plain", "6 * 7") as proc:
        assert proc.stdout.read().strip().endswith("42")
    cells = run(cli, kernel, ["1 + 1", output, error, setup, "--interrupt-after-ms", "600",
                              wait, "x + 1", pid], ["ok", "ok", "error", "ok", status, "ok", "ok"])
    assert cells[2].events["error"]
    cells[4].interrupted(exception)
    kind = "execute_result" if language == "julia" else "display_data"
    before, after = [cells[i].one(kind)["data"]["text/plain"].split()[-1] for i in (3, 6)]
    assert before.isdigit() and before == after
    for index, expected in [(0, "2"), (1, "hello"), (5, "42")]:
        cell = cells[index]
        values = [cell.stream("stdout")]
        for kind in ("execute_result", "display_data"):
            values.extend(e["data"].get("text/plain", "") for e in cell.events[kind])
        assert any(v.strip().endswith(expected) for v in values), (index, values)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", metavar="cli")
    parser.add_argument("--transport", choices=("tcp", "ipc"))
    parser.add_argument("--api", help="C API test executable (Python suites)")
    parser.add_argument("--comm", help="run only public comm API checks (Python, Julia, R)")
    parser.add_argument("--editor", help="C editor API test executable (Python and Wolfram suites)")
    parser.add_argument("suite", choices=("python", "julia", "r", "all", "wolfram"),
                        help="'all' runs Python, Julia and R; 'wolfram' requires the licensed lysithea kernel")
    args = parser.parse_args()
    signal.signal(signal.SIGALRM, timed_out)
    if args.comm:
        if args.suite == "wolfram":
            parser.error("no comm fixture for this suite")
        for language in ("python", "julia", "r"):
            if args.suite in (language, "all"):
                kernel = "python3" if language == "python" else kernel_for(args, language)
                with command(args, args.transport or "tcp", kernel, language,
                             binary=args.comm, timeout=150) as proc:
                    print(proc.stdout.read(), end="")
        return
    if args.suite in ("python", "all"):
        python(args)
        if args.api:
            with command(args, args.transport or "tcp", binary=args.api) as proc:
                proc.stdout.read()
            print("C API: concurrency, timeout, crash, async interruption, recovery and cancellation passed")
    for language in ("julia", "r"):
        if args.suite in (language, "all"):
            smoke(args, language)
    if args.suite == "wolfram":
        wolfram(args)
    print(f"{args.suite}: passed")


if __name__ == "__main__":
    main()
