#!/usr/bin/env python3
"""studio_panel.winwatch - the warning windows on the desktop (STUDIO-PANEL D15, owner 12-15: a modal window such as
«Low Disk Space» stalls a scenario run without a word).

One reading per call: EnumWindows over the visible titled top-level windows, their process (GetWindowThreadProcessId,
QueryFullProcessImageNameW) and their Win32 class (GetClassNameW) -> [api.Window]. A window is a `dialog` when its class
is #32770 (the standard dialog box of any process) or it is the second titled window of a GPU program
(guard_shell.GPU_PROGRAMS: a game or the editor that opened a message box of its own class) - the one with an owner
window (GW_OWNER), the main window has none. Measured 12-15: 0.95 ms.

A window is `iconic` when it is a minimized (IsIconic) top-level window of a GPU program: it presents nothing and a
scenario step waits on it without a word (STUDIO-PANEL-UX D15, 12-15 MEM-LEDGER scn-1215-232857: 427 s silent, ended
by "the window has a drawable area again"). Every Window carries both flags.

Windows only: elsewhere `scan()` returns the reason instead of a list, never an empty success.
"""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import api  # noqa: E402  the contract: Window

GW_OWNER = 4
DIALOG_CLASS = "#32770"  # the class Windows gives every standard dialog box (MessageBox, DialogBox)
PROCESS_QUERY_LIMITED_INFORMATION = 0x1000


def _user32():
    import ctypes
    from ctypes import wintypes
    user32 = ctypes.WinDLL("user32", use_last_error=True)
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    enum_proc = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    user32.EnumWindows.argtypes = (enum_proc, wintypes.LPARAM)
    user32.IsWindowVisible.argtypes = (wintypes.HWND,)
    user32.IsIconic.argtypes = (wintypes.HWND,)
    user32.GetWindowTextLengthW.argtypes = (wintypes.HWND,)
    user32.GetWindowTextW.argtypes = (wintypes.HWND, wintypes.LPWSTR, ctypes.c_int)
    user32.GetClassNameW.argtypes = (wintypes.HWND, wintypes.LPWSTR, ctypes.c_int)
    user32.GetWindow.argtypes = (wintypes.HWND, ctypes.c_uint)
    user32.GetWindow.restype = wintypes.HWND
    user32.GetWindowThreadProcessId.argtypes = (wintypes.HWND, ctypes.POINTER(wintypes.DWORD))
    kernel32.OpenProcess.argtypes = (wintypes.DWORD, wintypes.BOOL, wintypes.DWORD)
    kernel32.OpenProcess.restype = wintypes.HANDLE
    kernel32.QueryFullProcessImageNameW.argtypes = (wintypes.HANDLE, wintypes.DWORD, wintypes.LPWSTR,
                                                    ctypes.POINTER(wintypes.DWORD))
    kernel32.CloseHandle.argtypes = (wintypes.HANDLE,)
    return ctypes, wintypes, user32, kernel32, enum_proc


def _image(ctypes, wintypes, kernel32, pid, names):
    """The image name of a process (cached per scan: one OpenProcess per pid); "" when the process denies the query."""
    if pid in names:
        return names[pid]
    name = ""
    handle = kernel32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, pid)
    if handle:
        buf = ctypes.create_unicode_buffer(1024)
        size = wintypes.DWORD(len(buf))
        if kernel32.QueryFullProcessImageNameW(handle, 0, buf, ctypes.byref(size)):
            name = os.path.basename(buf.value)
        kernel32.CloseHandle(handle)
    names[pid] = name
    return name


def scan():
    """([api.Window], "") - every visible titled top-level window now; ([], reason) when windows cannot be listed."""
    if os.name != "nt":
        return [], "warning windows are listed on Windows only (EnumWindows)"
    from guard_shell import GPU_PROGRAMS  # api.py put .claude/tools on the path; the GPU program list has one home
    ctypes, wintypes, user32, kernel32, enum_proc = _user32()
    gpu = {p.lower() for p in GPU_PROGRAMS}
    found, names, owned = [], {}, []

    def visit(hwnd, _):
        if not user32.IsWindowVisible(hwnd):
            return True
        length = user32.GetWindowTextLengthW(hwnd)
        if length <= 0:
            return True
        title = ctypes.create_unicode_buffer(length + 1)
        user32.GetWindowTextW(hwnd, title, length + 1)
        cls = ctypes.create_unicode_buffer(256)
        user32.GetClassNameW(hwnd, cls, 256)
        pid = wintypes.DWORD(0)
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
        process = _image(ctypes, wintypes, kernel32, int(pid.value), names)
        found.append({"pid": int(pid.value), "process": process, "title": title.value, "cls": cls.value,
                      "dialog": False, "iconic": process.lower() in gpu and bool(user32.IsIconic(hwnd))})
        owned.append(bool(user32.GetWindow(hwnd, GW_OWNER)))
        return True

    if not user32.EnumWindows(enum_proc(visit), 0):
        return [], f"EnumWindows failed (Win32 error {ctypes.get_last_error()})"
    titled = {}
    for w in found:
        titled[w["pid"]] = titled.get(w["pid"], 0) + 1
    for w, has_owner in zip(found, owned):
        w["dialog"] = w["cls"] == DIALOG_CLASS or (w["process"].lower() in gpu and titled[w["pid"]] > 1 and has_owner)
    windows: list[api.Window] = found
    return windows, ""
