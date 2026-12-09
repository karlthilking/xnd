#!/usr/bin/env python3
import os
from pathlib import Path
from typing import Any, Dict, List, Optional

CWD = Path(__file__).resolve().parent
BIN = CWD / "bin"

INPUTS = CWD / "inputs"
OPENSSL_INPUT = INPUTS / "openssl_enc.in"
OPENSSL_INPUT_GB = 5
OPENSSL_INPUT_MB = OPENSSL_INPUT_GB << 10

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
    "haskell-collatz"
)

XND_EXECUTABLES = ("xnd_launch", "xnd_restart", "xnd_command")

CONFIG = {
    "conjugate_gradient": {
        "name": "Conjugate Gradient",
        "path": str(BIN / "01_conjugate_gradient"),
        "input": None,
        "args": ["-e", "15"],
    },
    "heat_diffusion": {
        "name": "Heat Diffusion (OpenMP)",
        "path": str(BIN / "02_heat_diffusion"),
        "input": None,
        "args": ["-g", "1024,1024", "-t", "8"],
    },
    "nbody": {
        "name": "N-Body",
        "path": str(BIN / "03_nbody"),
        "input": None,
        "args": ["-s", "25000", "-n", "2048"],
    },
    "jacobi": {
        "name": "Jacobi",
        "path": str(BIN / "04_jacobi"),
        "input": None,
        "args" : ["-i", "20000"],
    },
    "spectral_pde": {
        "name": "Spectral PDE",
        "path": "/opt/homebrew/bin/python3",
        "input": None,
        "args": [str(CWD / "05_spectral_pde.py")],
    },
    "nas_lu_c": {
        "name": "NAS LU Class C",
        "path": str(BIN / "lu.C.x"),
        "input": None,
        "args": [],
    },
    "nas_bt_c": {
        "name": "NAS BT Class C",
        "path": str(BIN / "bt.C.x"),
        "input": None,
        "args": [],
    },
    "nas_cg_c": {
        "name": "NAS CG Class C",
        "path": str(BIN / "cg.C.x"),
        "input": None,
        "args": [],
    },
    "openssl_enc": {
        "name": "OpenSSL AES-256-CBC enc",
        "path": "/usr/bin/openssl",
        "input": str(OPENSSL_INPUT),
        "args": [
            "enc", "-aes-256-cbc", "-pbkdf2", "-k", "testpassword123",
            "-in", str(OPENSSL_INPUT), "-out", "/dev/null",
        ],
    },
    "swift-await": {
        "name": "Swift Await",
        "path": str(BIN / "06-swift-await"),
        "input": None,
        "args": [],
    },
    "swift-task-sleep" : {
      "name" : "Swift Task.sleep",
      "path" : str (BIN / "07-swift-task-sleep"),
      "input" : None,
      "args" : [],
    },
    "dispatch-apply" : {
      "name" : "dispatch-apply",
      "path" : str (BIN / "08-dispatch-apply"),
      "input" : None,
      "args" : [],
    },
    "workq-kevent-qos" : {
      "name" : "workq-kevent-qos",
      "path" : str (BIN / "09-workq-kevent"),
      "input" : None,
      "args" : [
        "--kevent-function", "kevent_qos",
        "--iterations", "5000",
      ],
    },
    "workq-kevent64" : {
      "name" : "workq-kevent64",
      "path" : str (BIN / "09-workq-kevent"),
      "input" : None,
      "args" : [
        "--kevent-function", "kevent64",
        "--iterations", "5000",
      ],
    },
    "sigsuspend" : {
      "name" : "sigsuspend",
      "path" : str (BIN / "10-sigsuspend"),
      "input" : None,
      "args" : ["7500000"],
    },
    "cpp-async" : {
      "name" : "C++ std::async",
      "path" : str (BIN / "11-cpp-async"),
      "input" : None,
      "args" : ["-i", "100"],
    },
    "haskell-collatz" : {
      "name" : "Haskell Collatz",
      "path" : str (BIN / "12-haskell-collatz"),
      "input" : None,
      "args" : [],
    },
}

def display():
  for test_id in TESTS:
    cfg = CONFIG[test_id]
    if True:
      print (f"[{test_id}]")
      print (f"  name: {cfg['name']}")
      print (f"  path: {cfg['path']}")
    if len (cfg['args']) != 0:
      print (f"  args: {' '.join(cfg['args'])}")
    if cfg['input'] is not None:
      print (f" input: {cfg['input']}")
    print ("\n", end='')

def prepare_test(test_id: str):
    if not os.path.exists(CONFIG[test_id]["path"]):
        os.system(f"cd {CWD} && make --quiet -j8")
    if test_id == "openssl_enc" and not OPENSSL_INPUT.exists():
        INPUTS.mkdir(parents=True, exist_ok=True)
        os.system(f"dd if=/dev/urandom of={OPENSSL_INPUT} "
                  f"bs=1m count={OPENSSL_INPUT_MB} 2>/dev/null")

def cleanup_test(test_id: str):
    if test_id == "openssl_enc" and OPENSSL_INPUT.exists():
        os.system(f"rm -f {OPENSSL_INPUT}")

def get_test_argv(test_id: str) -> List[str]:
    cfg = CONFIG[test_id]
    return [cfg["path"]] + cfg["args"]
