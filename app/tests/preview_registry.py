"""Windows regression checks for Markdown Explorer handler ownership.

python app/tests/preview_registry.py [--build DIR]
    Call both DLL exports with HKCU, HKLM and HKCR mapped to temporary test keys.
python app/tests/preview_registry.py --installer [--previous-setup FILE]
    Also exercise the installer and CLI in a disposable local FastMD-QA-* account.
"""

import argparse
from contextlib import contextmanager, ExitStack
import ctypes
import ctypes.wintypes as wt
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import uuid
import winreg


HERE = Path(__file__).resolve().parent
HKCU, HKLM, HKCR = winreg.HKEY_CURRENT_USER, winreg.HKEY_LOCAL_MACHINE, winreg.HKEY_CLASSES_ROOT
CLASSES = r"Software\Classes"
PREVIEW_LIST = r"Software\Microsoft\Windows\CurrentVersion\PreviewHandlers"
PREVIEW = ("{8895B1C6-B41F-4C1C-A562-0D564250836F}", "{6F1A2C34-9B84-4B0E-9F6D-1C2E0A7B5D41}")
THUMB = ("{E357FCCD-A995-4576-B01F-234630154E96}", "{6F1A2C35-9B84-4B0E-9F6D-1C2E0A7B5D41}")
EXTENSIONS = (".md", ".markdown", ".mdown", ".mkd", ".mdx")
FOREIGN_PREVIEW = "{12345678-7000-4000-8020-123456789011}"
FOREIGN_THUMB = "{12345678-7000-4000-8020-123456789012}"
FOREIGN_PROGID = "FastMD.QA.OtherEditor"
UNINSTALL = r"Software\Microsoft\Windows\CurrentVersion\Uninstall\FastMD"
SETUP = "FastMD-Setup.exe"
DLL = "fastmd-preview.dll"


def check(condition, message):
    if not condition:
        raise AssertionError(message)
    print("[OK]", message, flush=True)


def slot(ext, handler):
    return rf"{CLASSES}\{ext}\shellex\{handler[0]}"


def server(handler):
    return rf"{CLASSES}\CLSID\{handler[1]}\InprocServer32"


def value(path, name="", root=HKCU):
    try:
        with winreg.OpenKey(root, path) as key:
            return winreg.QueryValueEx(key, name)
    except FileNotFoundError:
        return None


def put(path, data, name="", kind=winreg.REG_SZ, root=HKCU):
    with winreg.CreateKeyEx(root, path, access=winreg.KEY_SET_VALUE) as key:
        winreg.SetValueEx(key, name, 0, kind, data)


def drop(path):
    with winreg.OpenKey(HKCU, path, access=winreg.KEY_SET_VALUE) as key:
        winreg.DeleteValue(key, "")


def slots():
    return {(ext, h): value(slot(ext, h)) for ext in EXTENSIONS for h in (PREVIEW, THUMB)}


def dll_path(handler):
    registration = value(server(handler))
    return Path(registration[0]) if registration else None


@contextmanager
def temporary_registry():
    """Overrides apply to the calling process only. The real hives remain outside the test."""
    reg = ctypes.WinDLL("advapi32")
    override = reg.RegOverridePredefKey
    override.argtypes = [wt.HKEY, wt.HKEY]
    override.restype = wt.LONG
    delete = reg.RegDeleteTreeW
    delete.argtypes = [wt.HKEY, wt.LPCWSTR]
    delete.restype = wt.LONG
    prefix = rf"Software\FastMD-Preview-QA-{uuid.uuid4().hex}"
    with ExitStack() as cleanup:
        cleanup.callback(delete, HKCU, prefix)
        handles = [cleanup.enter_context(winreg.CreateKey(HKCU, prefix + "\\" + leaf))
                   for leaf in ("user", "machine", "classes")]
        for root, handle in zip((HKCU, HKLM, HKCR), handles):
            status = override(root, int(handle))
            if status:
                raise ctypes.WinError(status)
            cleanup.callback(override, root, None)
        yield


def test_dll(build):
    impl = ctypes.WinDLL(str(build / DLL))
    reg, unreg = impl.DllRegisterServer, impl.DllUnregisterServer
    with temporary_registry():
        put(slot(".md", PREVIEW), FOREIGN_PREVIEW)
        put(slot(".markdown", PREVIEW), "")
        put(slot(".markdown", THUMB), FOREIGN_THUMB)
        put(slot(".mdown", PREVIEW), PREVIEW[1].lower())
        put(slot(".mdown", THUMB), PREVIEW[1])  # wrong FastMD class for this slot
        put(slot(".mkd", THUMB), 7, kind=winreg.REG_DWORD)
        put(slot(".mdx", PREVIEW), "other application " * 8)
        put(slot(".mdx", THUMB), THUMB[1].lower())
        shared = slot(".mkd", PREVIEW)
        put(shared, "preserve", "NamedValue")
        put(shared + r"\Child", "also preserve")
        put(PREVIEW_LIST, "Other Preview", FOREIGN_PREVIEW)
        put(server(PREVIEW), r"C:\Previous\fastmd-preview.dll")
        put(server(THUMB), r"C:\Previous\fastmd-preview.dll")
        put(rf"{CLASSES}\.md", FOREIGN_PROGID)
        original = slots()

        check(reg() == 0, "DLL registration succeeds with occupied, empty and missing slots")
        for (ext, handler), before in original.items():
            want = before if before and before[0] != "" else (handler[1], winreg.REG_SZ)
            check(value(slot(ext, handler)) == want, f"registration preserves ownership of {ext} {handler[0]}")
        check(dll_path(PREVIEW) == dll_path(THUMB) == build / DLL, "both FastMD COM classes update to the current DLL")
        check(value(PREVIEW_LIST, PREVIEW[1]) is not None, "preview class is listed by Windows")

        put(slot(".markdown", PREVIEW), FOREIGN_PREVIEW)
        put(slot(".md", THUMB), FOREIGN_THUMB)
        before_remove = slots()
        check(unreg() == 0 and unreg() == 0, "DLL removal can be repeated after another editor takes two slots")
        for (ext, handler), before in before_remove.items():
            ours = before and isinstance(before[0], str) and before[0].casefold() == handler[1].casefold()
            check(value(slot(ext, handler)) == (None if ours else before), f"removal respects ownership of {ext} {handler[0]}")
        check(value(shared, "NamedValue") == ("preserve", winreg.REG_SZ) and
              value(shared + r"\Child") == ("also preserve", winreg.REG_SZ), "removal leaves other values and subkeys in an owned slot")
        check(dll_path(PREVIEW) is None and dll_path(THUMB) is None and value(PREVIEW_LIST, PREVIEW[1]) is None,
              "both COM classes and the FastMD preview list entry are removed")
        check(value(PREVIEW_LIST, FOREIGN_PREVIEW) == ("Other Preview", winreg.REG_SZ) and
              value(rf"{CLASSES}\.md") == (FOREIGN_PROGID, winreg.REG_SZ), "the foreign preview listing and editor association survive")

    with temporary_registry():
        put(slot(".md", PREVIEW), FOREIGN_PREVIEW, root=HKLM)
        put(slot(".md", PREVIEW), "")
        put(slot(".markdown", THUMB), FOREIGN_THUMB, root=HKLM)
        shared = rf"SystemFileAssociations\.mdx\shellex\{THUMB[0]}"
        put(shared, FOREIGN_THUMB, root=HKCR)
        check(reg() == 0, "mixed per-user and machine registrations succeed")
        check(value(slot(".md", PREVIEW)) == ("", winreg.REG_SZ) and value(slot(".markdown", THUMB)) is None,
              "a machine-wide handler is not shadowed by a new per-user value")
        check(value(slot(".md", THUMB)) == (THUMB[1], winreg.REG_SZ) and
              value(slot(".markdown", PREVIEW)) == (PREVIEW[1], winreg.REG_SZ), "the companion slots are registered independently")
        check(value(slot(".mdx", THUMB)) is None and value(shared, root=HKCR) == (FOREIGN_THUMB, winreg.REG_SZ),
              "a shared file type's existing thumbnail provider is not shadowed")
        check(unreg() == 0 and value(slot(".md", PREVIEW), root=HKLM) == (FOREIGN_PREVIEW, winreg.REG_SZ) and
              value(slot(".markdown", THUMB), root=HKLM) == (FOREIGN_THUMB, winreg.REG_SZ), "machine-wide entries survive removal")

    with temporary_registry():
        check(reg() == 0, "register both classes for the current DLL")
        put(server(PREVIEW), r"C:\Portable\fastmd-preview.dll")
        before = slots()
        check(unreg() == 0, "remove a registration after the preview COM class moves to another copy")
        check(all(value(slot(ext, PREVIEW)) == before[ext, PREVIEW] for ext in EXTENSIONS)
              and dll_path(PREVIEW) == Path(r"C:\Portable\fastmd-preview.dll") and value(PREVIEW_LIST, PREVIEW[1]),
              "the other copy's preview slots, COM class and preview listing survive")
        check(all(value(slot(ext, THUMB)) is None for ext in EXTENSIONS) and dll_path(THUMB) is None,
              "the current copy still removes its thumbnails independently")


def run(exe, *args):
    subprocess.run([exe, *args], check=True, timeout=90)


def wait_until(predicate):
    deadline = time.monotonic() + 20
    while time.monotonic() < deadline:
        if predicate():
            return True
        time.sleep(0.1)
    return predicate()


def check_activation_in_child():
    # COM can cache loaded DLLs. Exit before running another install or uninstall.
    code = """
import ctypes
import uuid

ole = ctypes.WinDLL("ole32")
assert ole.CoInitializeEx(None, 2) == 0
try:
    import sys
    for iid, clsid in zip(sys.argv[1::2], sys.argv[2::2]):
        guid = lambda s: (ctypes.c_byte * 16).from_buffer_copy(uuid.UUID(s).bytes_le)
        obj = ctypes.c_void_p()
        hr = ole.CoCreateInstance(guid(clsid), None, 1, guid(iid), ctypes.byref(obj))
        assert hr == 0 and obj, f"Could not activate {clsid}: 0x{hr & 0xFFFFFFFF:08X}"
        vtbl = ctypes.cast(obj, ctypes.POINTER(ctypes.POINTER(ctypes.c_void_p))).contents
        ctypes.WINFUNCTYPE(ctypes.c_ulong, ctypes.c_void_p)(vtbl[2])(obj)
finally:
    ole.CoUninitialize()
"""
    run(Path(sys.executable), "-c", code, *PREVIEW, *THUMB)


def test_installer(build, previous_setup):
    username = ctypes.create_unicode_buffer(256)
    size = wt.DWORD(len(username))
    if not ctypes.windll.advapi32.GetUserNameW(username, ctypes.byref(size)) or not username.value.startswith("FastMD-QA-"):
        raise RuntimeError("Run installer tests under a disposable local FastMD-QA-* account")
    target = Path(os.environ["LOCALAPPDATA"]) / "Programs" / "FastMD"
    shortcut = Path(os.environ["APPDATA"]) / "Microsoft/Windows/Start Menu/Programs/FastMD.lnk"
    build_setup = build / SETUP
    check(not target.exists() and not shortcut.exists() and value(UNINSTALL, "DisplayVersion") is None
          and not any(slots().values()) and dll_path(PREVIEW) is None and dll_path(THUMB) is None,
          "the installer is running in an unused test profile")
    shortcut.parent.mkdir(parents=True, exist_ok=True)

    editor_key = rf"{CLASSES}\.md"
    progid_key = rf"{CLASSES}\{FOREIGN_PROGID}"
    user_choice = r"Software\Microsoft\Windows\CurrentVersion\Explorer\FileExts\.md\UserChoice"
    choice_before = (value(user_choice, "ProgId"), value(user_choice, "Hash"))
    editor_command = f'"{os.environ["WINDIR"]}\\System32\\notepad.exe" "%1"'
    put(editor_key, FOREIGN_PROGID)
    put(progid_key + r"\shell\open\command", editor_command)
    put(slot(".md", PREVIEW), FOREIGN_PREVIEW)
    put(slot(".markdown", THUMB), FOREIGN_THUMB)
    # The active editor's preview is registered below its ProgID instead of directly on .mdown.
    put(rf"{CLASSES}\.mdown", FOREIGN_PROGID)
    put(progid_key + rf"\shellex\{PREVIEW[0]}", FOREIGN_PREVIEW)
    unchanged = {(ext, handler): value(slot(ext, handler)) for ext, handler in ((".md", PREVIEW), (".markdown", THUMB))}

    def installed_from(setup):
        return (target / SETUP).is_file() and (target / SETUP).read_bytes() == setup.read_bytes()

    def uninstall():
        run(target / SETUP, "/uninstall", "/S")
        removed = wait_until(lambda: not (target / "FastMD.exe").exists() and not (target / SETUP).exists()
                             and not shortcut.exists() and value(UNINSTALL, "DisplayVersion") is None)
        if not removed:
            files = sorted(p.name for p in target.iterdir()) if target.is_dir() else []
            print(f"Uninstall state: files={files}, shortcut={shortcut.exists()}, "
                  f"DisplayVersion={value(UNINSTALL, 'DisplayVersion')}", flush=True)
        check(removed, "the installed uninstaller removed the FastMD payload and its shortcut")

    initial = slots()
    run(build_setup, "/S", "/noassoc")
    check(installed_from(build_setup) and shortcut.is_file(), "/noassoc installs the build")
    check(slots() == initial and dll_path(PREVIEW) is None and dll_path(THUMB) is None, "/noassoc creates no Explorer registration")
    with tempfile.TemporaryDirectory(prefix="FastMD-Markdown-") as directory:
        document = Path(directory) / "outside.md"
        document.write_bytes(b"# Preserve outside\r\n")
        internal = target / "notes" / "inside.md"
        internal.parent.mkdir()
        internal.write_bytes(b"# Preserve inside\n")
        uninstall()
        check(slots() == initial and dll_path(PREVIEW) is None and dll_path(THUMB) is None, "/noassoc uninstall leaves existing slots intact")
        check(document.read_bytes() == b"# Preserve outside\r\n" and internal.read_bytes() == b"# Preserve inside\n",
              "Markdown files outside and inside the install directory survive")

    run(build / "FastMD.exe", "--register-preview")
    portable = slots()
    check(dll_path(PREVIEW) == dll_path(THUMB) == build / DLL, "the preview-only CLI registers the portable DLL")
    run(build_setup, "/S", "/noassoc")
    uninstall()
    check(slots() == portable and dll_path(PREVIEW) == dll_path(THUMB) == build / DLL and value(PREVIEW_LIST, PREVIEW[1]),
          "/noassoc uninstall preserves the separately registered portable copy")
    run(build / "FastMD.exe", "--unregister-preview")
    check(slots() == initial, "the preview-only CLI cleans up its own slots")

    run(build_setup, "/S")
    check(installed_from(build_setup) and dll_path(PREVIEW) == dll_path(THUMB) == target / DLL,
          "standard installation registers both classes for the installed DLL")
    check(all(value(slot(*key)) == entry for key, entry in unchanged.items()) and
          value(slot(".mdown", PREVIEW)) is None and value(progid_key + rf"\shellex\{PREVIEW[0]}") == (FOREIGN_PREVIEW, winreg.REG_SZ),
          "installation preserves direct and ProgID registrations of another editor")
    check(value(slot(".md", THUMB)) == (THUMB[1], winreg.REG_SZ) and
          value(slot(".mdown", THUMB)) == (THUMB[1], winreg.REG_SZ), "standard installation can claim vacant thumbnail slots")
    check(value(rf"{CLASSES}\.md\OpenWithProgids", "FastMD.Markdown") is not None, "FastMD remains available in Open With")
    check_activation_in_child()
    print("[OK] COM activates the installed preview and thumbnail handlers", flush=True)
    normal_slots = slots()
    run(build_setup, "/S", "/noassoc")
    check(slots() == normal_slots, "/noassoc keeps the slots owned by an earlier standard installation")
    put(slot(".md", THUMB), FOREIGN_THUMB)
    uninstall()
    check(value(slot(".md", THUMB)) == (FOREIGN_THUMB, winreg.REG_SZ) and value(slot(".mdx", PREVIEW)) is None,
          "uninstall preserves a new owner and removes FastMD's remaining slots")
    drop(slot(".md", THUMB))

    run(previous_setup or build_setup, "/S")
    put(slot(".md", PREVIEW), FOREIGN_PREVIEW)
    put(slot(".markdown", THUMB), FOREIGN_THUMB)
    put(slot(".mdown", PREVIEW), FOREIGN_PREVIEW)  # legacy installers could have claimed the direct slot
    old = slots()
    run(build_setup, "/S", "/noassoc")
    check(installed_from(build_setup) and slots() == old and dll_path(PREVIEW) == dll_path(THUMB) == target / DLL,
          "/noassoc upgrade retains the installation's earlier registrations")
    run(build_setup, "/S")
    check(all(value(slot(*key)) == entry for key, entry in unchanged.items()) and
          value(slot(".mdx", THUMB)) == (THUMB[1], winreg.REG_SZ),
          "standard upgrade preserves other handlers and keeps FastMD registered")
    uninstall()
    check(dll_path(PREVIEW) is None and dll_path(THUMB) is None and
          all(value(slot(ext, handler)) != (handler[1], winreg.REG_SZ) for ext in EXTENSIONS for handler in (PREVIEW, THUMB)),
          "uninstall after upgrading removes the earlier FastMD registrations")
    check(value(editor_key) == (FOREIGN_PROGID, winreg.REG_SZ) and
          value(progid_key + r"\shell\open\command") == (editor_command, winreg.REG_SZ) and
          (value(user_choice, "ProgId"), value(user_choice, "Hash")) == choice_before,
          "install, update and removal leave the default editor association intact")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, default=HERE.parent / "build" / "Release")
    parser.add_argument("--installer", action="store_true", help="also test setup in a disposable local FastMD-QA-* account")
    parser.add_argument("--previous-setup", type=Path, help="installer to upgrade from in the disposable account")
    args = parser.parse_args()
    test_dll(args.build.resolve())
    if args.installer:
        test_installer(args.build.resolve(), args.previous_setup.resolve() if args.previous_setup else None)
    print("RESULT PASS", flush=True)


if __name__ == "__main__":
    main()
