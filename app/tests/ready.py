"""Time a real FastMD window on the public large.md corpus in a test desktop.

python -X utf8 app/tests/ready.py path/to/1.4.3/FastMD.exe path/to/1.5.0/FastMD.exe
Launch numbers include Windows scheduling. A first search includes creation of the
input control and the case-insensitive search. Editor timing starts after find closes.
"""
import argparse
import ctypes
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time
import uuid
import winreg

import ui_smoke as ui


def until(read, timeout=15):
    deadline = time.perf_counter() + timeout
    while time.perf_counter() < deadline:
        value = read()
        if value:
            return value
        time.sleep(0.002)
    raise TimeoutError("FastMD did not reach the expected state")


def measure(exe, doc, expected_hash):
    key = "Software\\FastMD-Ready-" + uuid.uuid4().hex
    with tempfile.TemporaryDirectory() as profile:
        with winreg.CreateKey(winreg.HKEY_CURRENT_USER, key) as handle:
            winreg.SetValueEx(handle, "UpdateCheck", 0, winreg.REG_DWORD, 0)
        env = dict(os.environ, FASTMD_DATA=profile, FASTMD_REGKEY=key)
        before = time.perf_counter()
        proc = subprocess.Popen([exe, "--light", "--size=1000x800", doc], env=env)
        hwnd = None
        try:
            hwnd = until(lambda: next((h for h in ui.windows_of(proc.pid) if doc.name in ui.title_of(h)), None))
            until(lambda: ui.q(hwnd, "BLOCK_COUNT") == 46488)
            full = time.perf_counter()
            ui.u32.PostMessageW(hwnd, ui.WM_COMMAND, ui.CMD["FIND"], 0)
            field = until(lambda: ui.q(hwnd, "FIND_EDIT"))
            buf = ctypes.create_unicode_buffer("Mixed script")
            ui.u32.SendMessageW(field, 0x000C, 0, ctypes.addressof(buf))  # WM_SETTEXT
            until(lambda: ui.q(hwnd, "MATCHES") == 994)
            found = time.perf_counter()
            ui.u32.SendMessageW(hwnd, ui.WM_COMMAND, ui.CMD["FIND_CLOSE"], 0)
            until(lambda: not ui.q(hwnd, "FIND_OPEN"))
            start_edit = time.perf_counter()
            ui.u32.PostMessageW(hwnd, ui.WM_COMMAND, ui.CMD["EDIT_TOGGLE"], 0)
            until(lambda: ui.q(hwnd, "EDITING"))
            edited = time.perf_counter()
            if ui.q(hwnd, "SRC_HASH") != expected_hash or ui.q(hwnd, "EDIT_DIRTY"):
                raise RuntimeError("The complete source was not preserved")
            return dict(full_ms=(full - before) * 1000, first_search_ms=(found - full) * 1000,
                        enter_edit_ms=(edited - start_edit) * 1000)
        finally:
            if hwnd:
                ui.close_and_wait(proc, hwnd)
            if proc.poll() is None:
                proc.kill()
                proc.wait()
            winreg.DeleteKey(winreg.HKEY_CURRENT_USER, key)
            if proc.returncode:
                raise RuntimeError(f"FastMD exited with {proc.returncode}")


def save_copy(exe, original, copies):
    """Exercise source mode on a private UTF-8 BOM file. Verify the entire tail and a fresh reopen."""
    bom = b"\xef\xbb\xbf"
    text = original.decode("utf-8-sig") * copies
    expected = bom + ("X" + text).encode("utf-8")
    key = "Software\\FastMD-Ready-" + uuid.uuid4().hex
    with tempfile.TemporaryDirectory() as folder:
        doc = Path(folder) / "staged-save.md"
        doc.write_bytes(bom + text.encode("utf-8"))
        with winreg.CreateKey(winreg.HKEY_CURRENT_USER, key) as handle:
            winreg.SetValueEx(handle, "UpdateCheck", 0, winreg.REG_DWORD, 0)
        env = dict(os.environ, FASTMD_DATA=folder, FASTMD_REGKEY=key, FASTMD_TEST_HOOKS="1",
                   FASTMD_AUTOSAVE_MS="60000", FASTMD_TEST_ANSWER="leave:no")
        try:
            for reopen in (False, True):
                proc = subprocess.Popen([exe, "--light", doc], env=env)
                hwnd = None
                try:
                    hwnd = ui.find_window(proc.pid)
                    until(lambda: ui.q(hwnd, "STAGED_READ") and not ui.q(hwnd, "FULL_PENDING"), timeout=30)
                    if reopen:
                        if ui.q(hwnd, "SRC_LEN") != ui.u16("X" + text) or doc.read_bytes() != expected:
                            raise RuntimeError("Reopened source differs from the saved copy")
                        continue
                    start = time.perf_counter()
                    ui.testkey(hwnd, 0xBF, ui.KM_CTRL, wait=0)
                    until(lambda: ui.q(hwnd, "SOURCE_VIEW"), timeout=30)
                    opened = time.perf_counter()
                    ui.testkey(hwnd, ui.VK["home"], ui.KM_CTRL, wait=0)
                    ui.u32.SendMessageW(hwnd, ui.WM_CHAR, ord("X"), 0)
                    until(lambda: ui.q(hwnd, "EDIT_DIRTY"))
                    ui.u32.SendMessageW(hwnd, ui.WM_COMMAND, ui.CMD["SAVE"], 0)
                    until(lambda: not ui.q(hwnd, "EDIT_DIRTY"), timeout=30)
                    saved = time.perf_counter()
                    if doc.read_bytes() != expected:
                        raise RuntimeError("Saving changed the BOM or the unedited tail")
                finally:
                    if hwnd:
                        ui.close_and_wait(proc, hwnd)
                    if proc.poll() is None:
                        proc.kill()
                        proc.wait()
                    if proc.returncode:
                        raise RuntimeError(f"FastMD exited with {proc.returncode}")
            print(json.dumps(dict(build=exe.parent.name, saved_bytes=len(expected), reopened=True,
                                  source_ms=(opened - start) * 1000, input_save_ms=(saved - opened) * 1000)), flush=True)
        finally:
            winreg.DeleteKey(winreg.HKEY_CURRENT_USER, key)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exes", nargs="+", type=Path)
    parser.add_argument("--runs", type=int, default=5)
    parser.add_argument("--check-save", action="store_true", help="Save and reopen 1x and 10x copies with the last build")
    args = parser.parse_args()
    doc = ui.REPO / "bench/corpus/large.md"
    original = doc.read_bytes()
    expected_hash = ui.src_hash(original.decode("utf-8-sig"))
    for run in range(args.runs + 1):
        for exe in args.exes:
            row = measure(exe.resolve(strict=True), doc, expected_hash)
            print(json.dumps(dict(build=exe.parent.name, run=run, **row)), flush=True)
            if doc.read_bytes() != original:
                raise RuntimeError("The corpus changed")
    if args.check_save:
        for copies in (1, 10):
            save_copy(args.exes[-1].resolve(strict=True), original, copies)


if __name__ == "__main__":
    main()
