"""Exercise a real Windows console without using the caller's input queue.
在真实 Windows 控制台中测试，始终避开调用方的输入队列。
"""

from contextlib import contextmanager
import ctypes as c
from ctypes import wintypes as w
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import traceback


class Coord(c.Structure):
    _fields_ = [("x", w.SHORT), ("y", w.SHORT)]


class BufferInfo(c.Structure):
    _fields_ = [("size", Coord), ("cursor", Coord), ("attributes", w.WORD),
                ("window", w.SMALL_RECT), ("maximum", Coord)]


class Key(c.Structure):
    _fields_ = [("down", w.BOOL), ("repeat", w.WORD), ("key", w.WORD),
                ("scan", w.WORD), ("char", w.WCHAR), ("state", w.DWORD)]


class InputRecord(c.Structure):
    _fields_ = [("event", w.WORD), ("key", Key)]


class Cell(c.Structure):
    _fields_ = [("char", w.WCHAR), ("attributes", w.WORD)]


def kernel(name, result, *args):
    fn = getattr(c.WinDLL("kernel32", use_last_error=True), name)
    fn.argtypes, fn.restype = args, result
    return fn


processes = kernel("GetConsoleProcessList", w.DWORD, c.POINTER(w.DWORD), w.DWORD)
window = kernel("GetConsoleWindow", w.HWND)
visible = c.WinDLL("user32").IsWindowVisible
visible.argtypes = [w.HWND]
get_std = kernel("GetStdHandle", w.HANDLE, w.DWORD)
get_mode = kernel("GetConsoleMode", w.BOOL, w.HANDLE, c.POINTER(w.DWORD))
set_mode = kernel("SetConsoleMode", w.BOOL, w.HANDLE, w.DWORD)
open_file = kernel("CreateFileW", w.HANDLE, w.LPCWSTR, w.DWORD, w.DWORD, w.LPVOID, w.DWORD, w.DWORD, w.HANDLE)
close = kernel("CloseHandle", w.BOOL, w.HANDLE)
info = kernel("GetConsoleScreenBufferInfo", w.BOOL, w.HANDLE, c.POINTER(BufferInfo))
set_window = kernel("SetConsoleWindowInfo", w.BOOL, w.HANDLE, w.BOOL, c.POINTER(w.SMALL_RECT))
read = kernel("ReadConsoleOutputW", w.BOOL, w.HANDLE, c.POINTER(Cell), Coord, Coord, c.POINTER(w.SMALL_RECT))
write = kernel("WriteConsoleInputW", w.BOOL, w.HANDLE, c.POINTER(InputRecord), w.DWORD, c.POINTER(w.DWORD))


def check(ok):
    if not ok:
        raise c.WinError(c.get_last_error())


def private_console(child=None):
    expected = {os.getpid()}
    if child:
        assert child.poll() is None, child.returncode
        expected.add(child.pid)
    pids = (w.DWORD * 8)()
    n = processes(pids, len(pids))
    if n != len(expected) or set(pids[:n]) != expected or visible(window()):
        raise RuntimeError("Refusing input outside an isolated, hidden test console")


def modes():
    def mode(stream):
        value = w.DWORD()
        check(get_mode(get_std(stream), c.byref(value)))
        return value.value

    return mode(-10), mode(-11), mode(-12)


def screen():
    # CONOUT$ follows the active buffer across alternate-screen transitions.
    # 切换备用屏幕后，通过 CONOUT$ 取得当前活动缓冲区。
    handle = open_file("CONOUT$", 0x80000000, 3, None, 3, 0, None)
    check(handle != w.HANDLE(-1).value)
    try:
        buf = BufferInfo()
        check(info(handle, c.byref(buf)))
        width = buf.size.x
        rows = min(buf.cursor.y + 1, 100)
        cells = (Cell * (width * rows))()
        region = w.SMALL_RECT(0, buf.cursor.y + 1 - rows, width - 1, buf.cursor.y)
        check(read(handle, cells, Coord(width, rows), Coord(), c.byref(region)))
        # Skip the trailing cell of a full-width glyph without shifting later rows.
        # 跳过全角字符的尾格，避免后续行错位。
        lines = ("".join(cell.char for cell in cells[i:i + width] if not cell.attributes & 0x0200)
                 for i in range(0, len(cells), width))
        return "\n".join(line.replace("\0", " ").rstrip() for line in lines).rstrip()
    finally:
        close(handle)


class Console:
    def __init__(self, process):
        self.process = process

    def until(self, marker, *, prompt=False, changed_from=None):
        deadline = time.monotonic() + 7
        while True:
            view = screen()
            if marker in view and (not prompt or view.endswith("mint>")) and view.splitlines()[-1] != changed_from:
                return view
            if self.process.poll() is not None or time.monotonic() >= deadline:
                raise AssertionError((marker, self.process.returncode, view))
            time.sleep(.025)

    def send(self, text, *, enter=True, key=0xe7):
        # Check ownership before each batch, including navigation and approval keys.
        # 每批输入前核对控制台归属，包括导航键和审批按键。
        private_console(self.process)
        records = []
        for char in text + ("\r" if enter else ""):
            vk = 13 if char == "\r" else key
            records.extend(InputRecord(1, Key(down, 1, vk, 0, char, 0)) for down in (1, 0))
        written = w.DWORD()
        check(write(get_std(-10), (InputRecord * len(records))(*records), len(records), c.byref(written)))
        assert written.value == len(records)

    def exit(self):
        self.send("/exit")
        assert self.process.wait(timeout=5) == 0


@contextmanager
def launch(args, root, env):
    private_console()
    saved = modes()
    with subprocess.Popen(args, cwd=root, env=env) as process:
        try:
            yield Console(process)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)
    assert modes() == saved, (modes(), saved)


def hidden_runner(module, exercise):
    if len(sys.argv) == 2:
        startup = subprocess.STARTUPINFO()
        startup.dwFlags = subprocess.STARTF_USESHOWWINDOW
        startup.wShowWindow = subprocess.SW_HIDE
        with tempfile.TemporaryDirectory() as tmp:
            log = Path(tmp) / "failure.txt"
            # The base interpreter avoids attaching launcher shims to the private console.
            # 使用基础解释器，避免启动器进程额外接入独立控制台。
            cmd = [sys._base_executable, "-E", "-B", "-m", module, sys.argv[1], str(log)]
            result = subprocess.run(cmd, startupinfo=startup, creationflags=subprocess.CREATE_NEW_CONSOLE, timeout=50)
            if result.returncode:
                raise AssertionError(log.read_text(encoding="utf-8") if log.exists() else result.returncode)
        return
    try:
        private_console()
        buf = BufferInfo()
        output = get_std(-11)
        check(info(output, c.byref(buf)))
        rect = w.SMALL_RECT(0, 0, min(99, buf.maximum.x - 1), min(21, buf.maximum.y - 1))
        check(set_window(output, True, c.byref(rect)))
        check(set_mode(output, modes()[1] & ~0x0004))
        exercise()
    except Exception:
        Path(sys.argv[2]).write_text(traceback.format_exc(), encoding="utf-8", errors="replace")
        raise SystemExit(1)
