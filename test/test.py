#!/usr/bin/env python3
import os
import sys
import pty
import signal
import subprocess
import config
import time
from typing import Dict, List, Optional

USAGE = \
f"Usage: {sys.argv[0]} [options] ...\n" \
 "Options:\n" \
 " -t, --test ID_0,ID_1,...\n" \
 "  Run only the tests specified in this comma separated list of ids\n" \
 " -a, --all\n" \
 "  Run all registered tests (default)\n" \
 " -i, --ckpt-interval SECONDS\n" \
 "  Checkpoint interval to use for tests (default: 5)\n" \
 " -n, --iterations NUMBER\n" \
 "  Number of checkpoint/restart cycles per test (default: 3)\n" \
 " -h, --help\n" \
 "  Display this help message\n" \
 " -s, --show\n" \
 "  Show available tests and test configurations\n"

CKPT_MSG = "Checkpoint complete: "
CKPT_ENABLED = False

def print_exit_status(name: str, code: int) -> bool:
    if code == 0:
        print(f"[{name}] PASS: exited with exit code 0")
        return True
    else:
        print(f"[{name}] FAIL: exited with exit code {code}")
        return False

def try_set_ckpt_interval(xnd_command: str, interval: int) -> int:
    code = subprocess.run(
        [xnd_command, "--ckpt-interval", str(interval)],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL
    ).returncode
    return code

def set_ckpt_interval(
        xnd_command: str, interval: int, timeout: int) -> bool:
    code = 255
    deadline = time.time() + timeout
    while code != 0:
        time.sleep(1)
        code = try_set_ckpt_interval(xnd_command, interval)
        if code != 0 and time.time() >= deadline:
            return False
    return True

def enable_checkpoint(
        xnd: Dict[str, str], interval: int, timeout: int) -> bool:
    global CKPT_ENABLED
    xnd_command = xnd["xnd_command"]
    success = set_ckpt_interval(xnd_command, interval, timeout)
    if success:
        CKPT_ENABLED = True
    return success

def disable_checkpoint(xnd: Dict[str, str], timeout: int) -> bool:
    global CKPT_ENABLED
    xnd_command = xnd["xnd_command"]
    success = set_ckpt_interval(xnd_command, 0, timeout)
    if success:
        CKPT_ENABLED = False
    return success

def do_checkpoint(xnd: Dict[str, str]) -> bool:
    args = [xnd["xnd_command"], "--checkpoint"]
    code = subprocess.run(
        args, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL
    ).returncode
    if code != 0:
        print(f"{' '.join(args)} exited with exit code {code}")
        return False
    return True

def parse_checkpoint(master_fd: int) -> Optional[str]:
    with os.fdopen(master_fd, "r", errors="ignore") as pipe:
        for line in pipe:
            if CKPT_MSG in line:
                l = line.find(CKPT_MSG) + len(CKPT_MSG)
                return line[l:].rstrip('\n')
    return None

def await_checkpoint(
        xnd: Dict[str, str], fd: int, interval: int
) -> Optional[str]:
    global CKPT_ENABLED
    if not CKPT_ENABLED:
        time.sleep(interval)
        do_checkpoint(xnd)
    return parse_checkpoint(fd)

def kill_computation (xnd : Dict[str, str], pid : int):
  # Coordinator sends SIGKILL to all clients before exiting
  subprocess.run (
    [xnd["xnd_command"], "--kill"], timeout=5,
    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL
  )
  # In case the process exited/aborted before connecting to or creating
  # the coordinator process, manually kill the process group.
  try:
    os.killpg (pid, signal.SIGKILL)
  except:
    pass

def verify(
    test_id: str,
    ckpt_interval: int,
    iterations: int,
    xnd: Dict[str, str]
) -> bool:
    global CKPT_ENABLED
    name = config.CONFIG[test_id]["name"]

    if not config.prepare_test (test_id):
      return False

    argv = config.get_test_argv(test_id)
    print(f"Launching {name} (checkpoint interval: {ckpt_interval}s)")

    popen_restart = lambda ckpt_dir, slave_fd : (
      subprocess.Popen (
        [xnd["xnd_restart"], ckpt_dir],
        stdin=subprocess.DEVNULL, stdout=slave_fd, stderr=slave_fd,
        start_new_session=True, text=True, close_fds=True
      )
    )

    master_fd, slave_fd = pty.openpty ()
    proc = subprocess.Popen (
      [xnd["xnd_launch"], "--interval", str (ckpt_interval)] + argv,
      stdin=subprocess.DEVNULL, stdout=slave_fd, stderr=slave_fd,
      start_new_session=True, text=True, close_fds=True
    )

    CKPT_ENABLED = True
    os.close (slave_fd)

    ckpt_dir = await_checkpoint (xnd, master_fd, ckpt_interval)
    if ckpt_dir is None:
      print (f"[{name}] Exited before first checkpoint\n")
      code = proc.wait ()
      return print_exit_status (name, code)

    top_level_dir = None
    if ckpt_dir.rfind('/') != -1:
        top_level_dir = ckpt_dir[:ckpt_dir.rfind('/')]

    kill_computation (xnd, proc.pid)
    proc.wait ()

    for cycle in range (iterations):
        last = (cycle == iterations - 1)
        if last:
            ret = False
            master_fd, slave_fd = pty.openpty ()
            proc = popen_restart (ckpt_dir, slave_fd)
            os.close (slave_fd)

            disable_checkpoint(xnd, timeout=5)
            print(f"[{name}] restart {cycle + 1}/{iterations} "
                  f"(pid: {proc.pid})")

            code = proc.wait ()
            kill_computation (xnd, proc.pid)

            ret = print_exit_status (name, code)
            if top_level_dir is not None:
                os.system(f"rm -rf {top_level_dir}")
            return ret

        master_fd, slave_fd = pty.openpty ()
        proc = popen_restart (ckpt_dir, slave_fd)
        os.close(slave_fd)

        print(f"[{name}] restart {cycle + 1}/{iterations} "
              f"(pid: {proc.pid})")

        next_ckpt_dir = await_checkpoint(xnd, master_fd, ckpt_interval)
        if next_ckpt_dir is None:
            code = proc.wait()
            ret = print_exit_status(name, code)
            if top_level_dir is not None:
                os.system(f"rm -rf {top_level_dir}")
            return ret

        kill_computation (xnd, proc.pid)
        proc.wait ()
        ckpt_dir = next_ckpt_dir

    if top_level_dir is not None:
        os.system(f"rm -rf {top_level_dir}")
    return True

if __name__ == "__main__":
    test_ids = list(config.TESTS)
    ckpt_interval = 5
    iterations = 3

    argc = len(sys.argv)
    i = 1
    while i < argc:
        arg = sys.argv[i]
        if arg in ("-t", "--test"):
            test_ids = sys.argv[i + 1].split(",")
            i += 2
        elif arg in ("-a", "--all"):
            test_ids = list(config.TESTS)
            i += 1
        elif arg in ("-i", "--ckpt-interval"):
            ckpt_interval = int(sys.argv[i + 1])
            i += 2
        elif arg in ("-n", "--iterations"):
            iterations = int(sys.argv[i + 1])
            i += 2
        elif arg in ("-h", "--help"):
            print(USAGE)
            sys.exit(0)
        elif arg in ("-s", "--show"):
            config.display()
            sys.exit(0)
        else:
            print(f"Unrecognized argument: {arg}")
            print(USAGE)
            sys.exit(1)

    unknown = [t for t in test_ids if t not in config.CONFIG]
    if unknown:
        print(f"Unknown test id(s): {', '.join(unknown)}")
        sys.exit(1)

    xnd = {}
    for x in config.XND_EXECUTABLES:
      path = str (config.CWD.parent / x)
      if os.path.exists (path):
        xnd[x] = path
      else:
        print (f"Unable to find: {x}")
        sys.exit (1)

    print (f"Running {len (test_ids)} regression test(s)")
    print (f"C/R cycles per test: {iterations}\n")

    results = {}
    for test_id in test_ids:
        results[test_id] = verify(test_id, ckpt_interval, iterations, xnd)

    print("\nSummary:")
    failed = 0
    for test_id in test_ids:
      passed = results[test_id]
      name = config.CONFIG[test_id]['name']
      if not passed:
        failed = failed + 1
        print (f"[{'FAIL'}] {name} ({test_id})")
      else:
        print (f"[{'PASS'}] {name} ({test_id})")
      config.cleanup_test (test_id)

    if failed != 0:
      sys.exit (1)

    sys.exit(0)
