"""Print the symbolized call stack of every thread of a live (hung) Windows process.

Usage: python .claude/tools/hang_stacks.py <pid> [--out FILE] [--frames N] [--minidump FILE.dmp]
--minidump first writes a small dump (threads, modules, handles: MiniDumpWriteDump) for a debugger later.

Uses dbghelp (SymInitialize with the process's own module PDBs, StackWalk64) through ctypes; no debugger
needed. Each thread is suspended only while its stack is walked.
"""
import argparse
import ctypes
import ctypes.wintypes as wt
import sys

k32 = ctypes.WinDLL("kernel32", use_last_error=True)
dbg = ctypes.WinDLL("dbghelp", use_last_error=True)

PROCESS_ALL = 0x1F0FFF
THREAD_ALL = 0x1F03FF
TH32CS_SNAPTHREAD = 0x4
CONTEXT_FULL_AMD64 = 0x10000B
IMAGE_FILE_MACHINE_AMD64 = 0x8664
SYMOPT_UNDNAME, SYMOPT_DEFERRED_LOADS, SYMOPT_LOAD_LINES = 0x2, 0x4, 0x10


class THREADENTRY32(ctypes.Structure):
    _fields_ = [("dwSize", wt.DWORD), ("cntUsage", wt.DWORD), ("th32ThreadID", wt.DWORD),
                ("th32OwnerProcessID", wt.DWORD), ("tpBasePri", ctypes.c_long), ("tpDeltaPri", ctypes.c_long),
                ("dwFlags", wt.DWORD)]


class ADDRESS64(ctypes.Structure):
    _fields_ = [("Offset", ctypes.c_uint64), ("Segment", wt.WORD), ("Mode", ctypes.c_int)]


class KDHELP64(ctypes.Structure):
    _fields_ = [("data", ctypes.c_uint64 * 24)]


class STACKFRAME64(ctypes.Structure):
    _fields_ = [("AddrPC", ADDRESS64), ("AddrReturn", ADDRESS64), ("AddrFrame", ADDRESS64),
                ("AddrStack", ADDRESS64), ("AddrBStore", ADDRESS64), ("FuncTableEntry", ctypes.c_void_p),
                ("Params", ctypes.c_uint64 * 4), ("Far", wt.BOOL), ("Virtual", wt.BOOL),
                ("Reserved", ctypes.c_uint64 * 3), ("KdHelp", KDHELP64)]


class SYMBOL_INFO(ctypes.Structure):
    _fields_ = [("SizeOfStruct", wt.ULONG), ("TypeIndex", wt.ULONG), ("Reserved", ctypes.c_uint64 * 2),
                ("Index", wt.ULONG), ("Size", wt.ULONG), ("ModBase", ctypes.c_uint64), ("Flags", wt.ULONG),
                ("Value", ctypes.c_uint64), ("Address", ctypes.c_uint64), ("Register", wt.ULONG),
                ("Scope", wt.ULONG), ("Tag", wt.ULONG), ("NameLen", wt.ULONG), ("MaxNameLen", wt.ULONG),
                ("Name", ctypes.c_char * 512)]


class IMAGEHLP_LINE64(ctypes.Structure):
    _fields_ = [("SizeOfStruct", wt.DWORD), ("Key", ctypes.c_void_p), ("LineNumber", wt.DWORD),
                ("FileName", ctypes.c_char_p), ("Address", ctypes.c_uint64)]


# x64 CONTEXT is 1232 bytes, 16-aligned; Rip at 0xF8, Rsp at 0x98, Rbp at 0xA0, ContextFlags at 0x30.
CTX_SIZE, OFF_FLAGS, OFF_RSP, OFF_RBP, OFF_RIP = 1232, 0x30, 0x98, 0xA0, 0xF8

k32.OpenProcess.restype = wt.HANDLE
k32.OpenThread.restype = wt.HANDLE
k32.CreateToolhelp32Snapshot.restype = wt.HANDLE
dbg.SymFunctionTableAccess64.restype = ctypes.c_void_p
dbg.SymFunctionTableAccess64.argtypes = [wt.HANDLE, ctypes.c_uint64]
dbg.SymGetModuleBase64.restype = ctypes.c_uint64
dbg.SymGetModuleBase64.argtypes = [wt.HANDLE, ctypes.c_uint64]
FTA = ctypes.WINFUNCTYPE(ctypes.c_void_p, wt.HANDLE, ctypes.c_uint64)
GMB = ctypes.WINFUNCTYPE(ctypes.c_uint64, wt.HANDLE, ctypes.c_uint64)
fta_cb = FTA(lambda h, a: dbg.SymFunctionTableAccess64(h, a))
gmb_cb = GMB(lambda h, a: dbg.SymGetModuleBase64(h, a))
dbg.SymInitialize.argtypes = [wt.HANDLE, ctypes.c_char_p, wt.BOOL]
dbg.SymCleanup.argtypes = [wt.HANDLE]
dbg.SymFromAddr.argtypes = [wt.HANDLE, ctypes.c_uint64, ctypes.POINTER(ctypes.c_uint64), ctypes.c_void_p]
dbg.SymGetLineFromAddr64.argtypes = [wt.HANDLE, ctypes.c_uint64, ctypes.POINTER(wt.DWORD), ctypes.c_void_p]
k32.SuspendThread.argtypes = k32.ResumeThread.argtypes = k32.CloseHandle.argtypes = [wt.HANDLE]
k32.GetThreadContext.argtypes = [wt.HANDLE, ctypes.c_void_p]
k32.GetThreadDescription.argtypes = [wt.HANDLE, ctypes.POINTER(ctypes.c_wchar_p)]
k32.Thread32First.argtypes = k32.Thread32Next.argtypes = [wt.HANDLE, ctypes.c_void_p]
dbg.StackWalk64.argtypes = [wt.DWORD, wt.HANDLE, wt.HANDLE, ctypes.POINTER(STACKFRAME64), ctypes.c_void_p,
                            ctypes.c_void_p, FTA, GMB, ctypes.c_void_p]


def thread_ids(pid):
    snap = k32.CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0)
    entry = THREADENTRY32()
    entry.dwSize = ctypes.sizeof(entry)
    ids = []
    ok = k32.Thread32First(snap, ctypes.byref(entry))
    while ok:
        if entry.th32OwnerProcessID == pid:
            ids.append(entry.th32ThreadID)
        ok = k32.Thread32Next(snap, ctypes.byref(entry))
    k32.CloseHandle(snap)
    return ids


def thread_name(th):
    ptr = ctypes.c_wchar_p()
    try:
        if k32.GetThreadDescription(th, ctypes.byref(ptr)) >= 0 and ptr.value:
            return ptr.value
    except AttributeError:
        pass
    return ""


def describe(proc, addr):
    sym = SYMBOL_INFO()
    sym.SizeOfStruct = 88  # sizeof(SYMBOL_INFO) with Name[1]
    sym.MaxNameLen = 511
    disp = ctypes.c_uint64()
    name = "?"
    if dbg.SymFromAddr(proc, addr, ctypes.byref(disp), ctypes.byref(sym)):
        name = sym.Name.decode(errors="replace")
    line = IMAGEHLP_LINE64()
    line.SizeOfStruct = ctypes.sizeof(line)
    d32 = wt.DWORD()
    where = ""
    if dbg.SymGetLineFromAddr64(proc, addr, ctypes.byref(d32), ctypes.byref(line)):
        where = f"  {line.FileName.decode(errors='replace')}:{line.LineNumber}"
    return f"{name}{where}"


def walk(proc, tid, max_frames):
    th = k32.OpenThread(THREAD_ALL, False, tid)
    if not th:
        return [f"<OpenThread failed {ctypes.get_last_error()}>"], ""
    name = thread_name(th)
    raw = ctypes.create_string_buffer(CTX_SIZE + 16)
    base = (ctypes.addressof(raw) + 15) & ~15
    ctypes.c_uint32.from_address(base + OFF_FLAGS).value = CONTEXT_FULL_AMD64
    lines = []
    k32.SuspendThread(th)
    try:
        if not k32.GetThreadContext(th, ctypes.c_void_p(base)):
            return [f"<GetThreadContext failed {ctypes.get_last_error()}>"], name
        frame = STACKFRAME64()
        frame.AddrPC.Offset = ctypes.c_uint64.from_address(base + OFF_RIP).value
        frame.AddrStack.Offset = ctypes.c_uint64.from_address(base + OFF_RSP).value
        frame.AddrFrame.Offset = ctypes.c_uint64.from_address(base + OFF_RBP).value
        frame.AddrPC.Mode = frame.AddrStack.Mode = frame.AddrFrame.Mode = 3  # AddrModeFlat
        for _ in range(max_frames):
            if not dbg.StackWalk64(IMAGE_FILE_MACHINE_AMD64, proc, th, ctypes.byref(frame), ctypes.c_void_p(base),
                                   None, fta_cb, gmb_cb, None):
                break
            if frame.AddrPC.Offset == 0:
                break
            lines.append(describe(proc, frame.AddrPC.Offset))
    finally:
        k32.ResumeThread(th)
        k32.CloseHandle(th)
    return lines, name


def minidump(proc, pid, path):
    """MiniDumpWithThreadInfo | WithUnloadedModules | WithHandleData: small, enough for stacks in a debugger."""
    k32.CreateFileW.restype = wt.HANDLE
    k32.CreateFileW.argtypes = [wt.LPCWSTR, wt.DWORD, wt.DWORD, ctypes.c_void_p, wt.DWORD, wt.DWORD, wt.HANDLE]
    dbg.MiniDumpWriteDump.argtypes = [wt.HANDLE, wt.DWORD, wt.HANDLE, wt.DWORD, ctypes.c_void_p, ctypes.c_void_p,
                                      ctypes.c_void_p]
    fh = k32.CreateFileW(path, 0x40000000, 0, None, 2, 0x80, None)  # GENERIC_WRITE, CREATE_ALWAYS, NORMAL
    if not fh or fh == wt.HANDLE(-1).value:
        return f"minidump: CreateFile({path}) failed: {ctypes.get_last_error()}"
    ok = dbg.MiniDumpWriteDump(proc, pid, fh, 0x1000 | 0x20 | 0x4, None, None, None)
    err = ctypes.get_last_error()
    k32.CloseHandle(fh)
    return f"minidump -> {path}" if ok else f"minidump failed: {err}"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("pid", type=int)
    ap.add_argument("--out")
    ap.add_argument("--frames", type=int, default=40)
    ap.add_argument("--minidump")
    args = ap.parse_args()
    proc = k32.OpenProcess(PROCESS_ALL, False, args.pid)
    if not proc:
        sys.exit(f"OpenProcess({args.pid}) failed: {ctypes.get_last_error()}")
    if args.minidump:  # before the walk: the threads are still where the hang left them
        print(minidump(proc, args.pid, args.minidump))
    dbg.SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES)
    if not dbg.SymInitialize(proc, None, True):
        sys.exit(f"SymInitialize failed: {ctypes.get_last_error()}")
    out = []
    for tid in thread_ids(args.pid):
        frames, name = walk(proc, tid, args.frames)
        out.append(f"=== thread {tid} {name}")
        out.extend(f"  {i:2d} {f}" for i, f in enumerate(frames))
    dbg.SymCleanup(proc)
    text = "\n".join(out) + "\n"
    if args.out:
        with open(args.out, "w", encoding="utf-8") as fh:
            fh.write(text)
        print(f"{len(thread_ids(args.pid))} threads -> {args.out}")
    else:
        sys.stdout.write(text)


if __name__ == "__main__":
    main()
