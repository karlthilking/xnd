#!/usr/bin/env python3
import os
import subprocess
from pathlib import Path
from typing import Any, Dict, List, Optional

CWD = Path(__file__).resolve().parent
BIN = CWD / "bin"
INPUTS = CWD / "inputs"

TESTS = (
    "conjugate_gradient",
    "heat_diffusion",
    "nbody",
    "jacobi",
    "spectral_pde",
    "nas_lu_c",
    "nas_bt_c",
    "nas_cg_c",
    "openssl_enc",
    "swift-await",
    "swift-task-sleep",
    "dispatch-apply",
    "workq-kevent-qos",
    "workq-kevent64",
    "sigsuspend",
    "cpp-async",
    "haskell-collatz",
    "gzip-random",
)

XND_EXECUTABLES = ("xnd_launch", "xnd_restart", "xnd_command")

CONFIG = {
    "conjugate_gradient": {
        "name" : "Conjugate Gradient",
        "path" : str(BIN / "01-conjugate-gradient"),
        "prepare" : None,
        "cleanup" : None,
        "args" : ["-e", "15"],
    },
    "heat_diffusion": {
        "name" : "Heat Diffusion (OpenMP)",
        "path" : str(BIN / "02-heat-diffusion"),
        "prepare" : None,
        "cleanup" : None,
        "args" : ["-g", "1024,1024", "-t", "8"],
    },
    "nbody": {
        "name" : "N-Body",
        "path" : str(BIN / "03-nbody"),
        "prepare" : None,
        "cleanup" : None,
        "args" : ["-s", "25000", "-n", "2048"],
    },
    "jacobi": {
        "name" : "Jacobi",
        "path" : str (BIN / "04-jacobi"),
        "prepare" : None,
        "cleanup" : None,
        "args" : ["-i", "20000"],
    },
    "spectral_pde": {
        "name" : "Spectral PDE",
        "path" : "/opt/homebrew/bin/python3",
        "prepare" : None,
        "cleanup" : None,
        "args" : [str (CWD / "05-spectral-pde.py")],
    },
    "nas_lu_c" : {
        "name" : "NAS LU Class C",
        "path" : str (BIN / "lu.C.x"),
        "prepare" : None,
        "cleanup" : None,
        "args" : [],
    },
    "nas_bt_c" : {
        "name" : "NAS BT Class C",
        "path" : str (BIN / "bt.C.x"),
        "prepare" : None,
        "cleanup" : None,
        "args" : [],
    },
    "nas_cg_c": {
        "name" : "NAS CG Class C",
        "path" : str (BIN / "cg.C.x"),
        "prepare" : None,
        "cleanup" : None,
        "args" : [],
    },
    "openssl_enc": {
        "name" : "OpenSSL AES-256-CBC enc",
        "path" : "/usr/bin/openssl",
        "prepare" : [
          "dd", "if=/dev/urandom", "of=" + str (INPUTS / "openssl_enc.in"),
          "bs=1g", "count=5",
        ],
        "cleanup" : [
          "rm", "-f", str (INPUTS / "openssl_enc.in"),
        ],
        "args": [
            "enc", "-aes-256-cbc", "-pbkdf2", "-k", "testpassword123",
            "-in", str (INPUTS / "openssl_enc.in"), "-out", "/dev/null",
        ],
    },
    "swift-await": {
        "name" : "Swift Await",
        "path" : str(BIN / "06-swift-await"),
        "prepare" : None,
        "cleanup" : None,
        "args" : [],
    },
    "swift-task-sleep" : {
      "name" : "Swift Task.sleep",
      "path" : str (BIN / "07-swift-task-sleep"),
      "prepare" : None,
      "cleanup" : None,
      "args" : [],
    },
    "dispatch-apply" : {
      "name" : "dispatch-apply",
      "path" : str (BIN / "08-dispatch-apply"),
      "prepare" : None,
      "cleanup" : None,
      "args" : [],
    },
    "workq-kevent-qos" : {
      "name" : "workq-kevent-qos",
      "path" : str (BIN / "09-workq-kevent"),
      "prepare" : None,
      "cleanup" : None,
      "args" : [
        "--kevent-function", "kevent_qos",
        "--iterations", "5000",
      ],
    },
    "workq-kevent64" : {
      "name" : "workq-kevent64",
      "path" : str (BIN / "09-workq-kevent"),
      "prepare" : None,
      "cleanup" : None,
      "args" : [
        "--kevent-function", "kevent64",
        "--iterations", "5000",
      ],
    },
    "sigsuspend" : {
      "name" : "sigsuspend",
      "path" : str (BIN / "10-sigsuspend"),
      "prepare" : None,
      "cleanup" : None,
      "args" : ["7500000"],
    },
    "cpp-async" : {
      "name" : "C++ std::async",
      "path" : str (BIN / "11-cpp-async"),
      "prepare" : None,
      "cleanup" : None,
      "args" : ["-i", "100"],
    },
    "haskell-collatz" : {
      "name" : "Haskell Collatz",
      "path" : str (BIN / "12-haskell-collatz"),
      "prepare" : None,
      "cleanup" : None,
      "args" : [],
    },
    "gzip-random" : {
      "name" : "gzip 5gb random",
      "path" : "gzip",
      "prepare" : [
        "dd", "if=/dev/urandom", "of=" + str (INPUTS / "gzip-random.in"),
        "bs=1g", "count=2",
      ],
      "cleanup" : [
        "rm", "-f", str (INPUTS / "gzip-random.in"),
        str (INPUTS / "gzip-random.in.gz"),
      ],
      "args" : [
        "--best", str (INPUTS / "gzip-random.in"),
      ]
    },
}

def format_args (args : list[str]) -> str:
  for i, arg in enumerate (args):
    if str (BIN) in arg or str (CWD) in arg or str (INPUTS) in arg:
      args[i] = os.path.basename (arg)
  return ' '.join (args)

def display_test (test_id : str):
  '''
  Display test configuration (name, path, prepare, cleanup, args)
  '''
  cfg = CONFIG[test_id]
  if True:
    print (f"[{test_id}]")
    print (f"  name: {cfg['name']}")
    print (f"  path: {os.path.basename (cfg['path'])}")
  if cfg['prepare'] is not None:
    print (f"  prepare: {format_args (cfg['prepare'])}")
  if cfg['cleanup'] is not None:
    print (f"  cleanup: {format_args (cfg['cleanup'])}")
  if len (cfg['args']) != 0:
    print (f"  args: {format_args (cfg['args'])}")
  print ("\n", end='')

def display ():
  for test_id in TESTS:
    display_test (test_id)

def prepare_test (test_id : str) -> bool:
  test = CONFIG[test_id]
  argv = test["prepare"]
  if argv is not None:
    proc = subprocess.run (
      argv, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL
    )
    if proc.returncode != 0:
      print (f"[{test_id}] Test prepared failed: {' '.join (argv)}")
      return False
  return True

def cleanup_test (test_id : str) -> bool:
  test = CONFIG[test_id]
  argv = test["cleanup"]
  if argv is not None:
    proc = subprocess.run (
      argv, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL
    )
    if proc.returncode != 0:
      print (f"[{test_id}] Test cleanup failed: {' '.join (argv)}")
      return False
  return True

def get_test_argv(test_id: str) -> List[str]:
    cfg = CONFIG[test_id]
    return [cfg["path"]] + cfg["args"]
