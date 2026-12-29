# SPDX-License-Identifier: Apache-2.0
"""Runs the finished tt-smi.exe with the real driver and card, the way a person does.

    python e2e.py <tt-smi.exe> <ttwind-info.exe>            only looks at the cards
    python e2e.py <tt-smi.exe> <ttwind-info.exe> --reset    also restarts all cards; nothing may use them

The live view runs in a hidden console window, in which this script presses keys and reads the text.
"""
import ctypes as C
import ctypes.wintypes as W
import json
import pathlib
import re
import subprocess
import sys
import tempfile
import time

SMI, INFO = (str(pathlib.Path(p).resolve()) for p in sys.argv[1:3])
failed = 0
sys.stdout.reconfigure(encoding="utf-8", errors="replace")


def check(name, good, seen=""):
    global failed
    failed += not good
    print("ok    " if good else "WRONG ", name, "" if good else f"| {seen}", flush=True)


def run(exe, *args, **more):
    return subprocess.run([exe, *args], capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=120, **more)


def at_rest():
    return "at rest" in run(INFO, "status").stdout


# ---- the live view ----
k = C.WinDLL("kernel32", use_last_error=True)
k.CreateFileW.restype = W.HANDLE
k.CreateFileW.argtypes = [W.LPCWSTR, W.DWORD, W.DWORD, C.c_void_p, W.DWORD, W.DWORD, W.HANDLE]
k.CloseHandle.argtypes = [W.HANDLE]


class Info(C.Structure):
    _fields_ = [("size", W._COORD), ("cursor", W._COORD), ("attributes", W.WORD), ("window", W.SMALL_RECT), ("most", W._COORD)]


class Key(C.Structure):
    _fields_ = [("type", W.WORD), ("down", W.BOOL), ("repeat", W.WORD), ("key", W.WORD), ("scan", W.WORD), ("char", W.WCHAR),
                ("state", W.DWORD)]


class Mouse(C.Structure):
    _fields_ = [("type", W.DWORD), ("x", C.c_short), ("y", C.c_short), ("buttons", W.DWORD), ("state", W.DWORD), ("flags", W.DWORD)]


k.GetConsoleScreenBufferInfo.argtypes = [W.HANDLE, C.POINTER(Info)]
k.ReadConsoleOutputCharacterW.argtypes = [W.HANDLE, W.LPWSTR, W.DWORD, W._COORD, C.POINTER(W.DWORD)]
k.WriteConsoleInputW.argtypes = [W.HANDLE, C.c_void_p, W.DWORD, C.POINTER(W.DWORD)]


class Live:
    def __init__(self, *args):
        hidden = subprocess.STARTUPINFO(dwFlags=subprocess.STARTF_USESHOWWINDOW, wShowWindow=0)
        self.process = subprocess.Popen([SMI, *args], creationflags=subprocess.CREATE_NEW_CONSOLE, startupinfo=hidden)
        time.sleep(1.5)

    def _console(self, name, work):
        k.FreeConsole()
        if not k.AttachConsole(self.process.pid):
            return ""
        handle = k.CreateFileW(name, 0xC0000000, 3, None, 3, 0, None)
        try:
            return work(handle)
        finally:
            k.CloseHandle(handle)
            k.FreeConsole()

    def text(self):
        def read(handle):
            info, lines, count = Info(), [], W.DWORD()
            k.GetConsoleScreenBufferInfo(handle, C.byref(info))
            for y in range(info.window.Top, info.window.Bottom + 1):
                line = C.create_unicode_buffer(info.size.X * 2 + 1)
                k.ReadConsoleOutputCharacterW(handle, line, info.size.X, W._COORD(0, y), C.byref(count))
                lines.append(line.value.rstrip())
            return "\n".join(lines)
        return self._console("CONOUT$", read)

    def press(self, char, key=0, control=False):
        def write(handle):
            for down in (1, 0):
                k.WriteConsoleInputW(handle, C.byref(Key(1, down, 1, key, 0, char, 8 if control else 0)), 1, C.byref(W.DWORD()))
        self._console("CONIN$", write)
        time.sleep(0.8)
        return self.text() if self.process.poll() is None else ""

    def click(self, column, row):
        def write(handle):
            for button in (1, 0):
                k.WriteConsoleInputW(handle, C.byref(Mouse(2, column, row, button, 0, 0)), 1, C.byref(W.DWORD()))
        self._console("CONIN$", write)
        time.sleep(0.8)
        return self.text()

    def ended(self):
        try:
            return self.process.wait(5)
        except subprocess.TimeoutExpired:
            self.process.kill()
            return "still running"


# ---- options ----
r = run(SMI, "-v")
check("version", r.returncode == 0 and re.fullmatch(r"\d+\.\d+\.\d+\n", r.stdout), r)
check("help", "usage: tt-smi" in run(SMI, "-h").stdout)
for wrong in (["-x"], ["-s", "-r"], ["-glx_reset"], ["-r", "99"], ["-r", "0000:ff:1f.7"], ["-r", "-1"]):
    r = run(SMI, *wrong)
    check(f"refuses {' '.join(wrong)}", r.returncode == 1 and r.stderr.startswith("tt-smi: ") and not r.stdout, r)
r = run(SMI)
check("live view without a terminal", r.returncode == 1 and "needs a terminal" in r.stderr, r)

# ---- the same cards and values as ttwind-info ----
rested = at_rest()
cards = run(INFO).stdout.count("PCI location")
check("there is a card", cards > 0)
r = run(SMI, "-ls")
check("lists every card", r.returncode == 0 and len(r.stdout.splitlines()) == cards + 1, r)
r = run(SMI, "-s")
snapshot = json.loads(r.stdout)
check("JSON has every card", r.returncode == 0 and len(snapshot["device_info"]) == cards, r.stderr)
CHANGES = {5, 6, 7, 8, 11, 14, 15, 16, 17, 18, 19, 20, 31, 32, 41, 42, 43, 44, 45, 51, 54, 65, 66, 67, 68, 73, 74, 76, 77}
bus_ids = re.findall(r"PCI location\s*: (\S+)", run(INFO).stdout)
for number in range(1, cards + 1):
    entries = re.findall(r"^\s*(\d+)\s+\S+\s+0x([0-9a-f]{8})", run(INFO, f"card={number}", "telemetry", "ids").stdout, re.M)
    device = next(d for d in snapshot["device_info"] if d["board_info"]["bus_id"] == bus_ids[number - 1])
    ours = [int(v, 16) for v in device["smbus_telem"].values() if v]
    same = [(tag, value) for tag, value in entries if int(tag) not in CHANGES]
    check(f"card {number}: the {len(same)} fixed values of ttwind-info", len(same) > 20 and all(int(v, 16) in ours for _, v in same))
    check(f"card {number}: as many values as ttwind-info", len(ours) == len(entries), (len(ours), len(entries)))

    health = {finding["what"]: finding["result"] for finding in device["tt_wind"]["health"]}
    check(f"card {number}: health, and no problem", len(health) == 6 and "problem" not in health.values(), health)

with tempfile.TemporaryDirectory() as folder:
    file = pathlib.Path(folder, "new", "a.json")
    r = run(SMI, "-f", str(file))
    check("saves to a file in a new folder", r.returncode == 0 and json.loads(file.read_text("utf-8"))["device_info"], r)
    file = pathlib.Path(folder, "b.json")
    r = run(SMI, "-s", "-f", str(file), "--use_luwen")
    check("prints and saves", r.returncode == 0 and json.loads(r.stdout) == json.loads(file.read_text("utf-8")), r.stderr)
    r = run(SMI, "-f", folder)
    check("says why it cannot save", r.returncode == 1 and folder in r.stderr, r)
r = run(SMI, "-f")
file = pathlib.Path(r.stdout.partition("Saved tt-smi log to: ")[2].strip())
check("saves without a name", file.is_file() and file.parent == pathlib.Path.home() / "tt_smi_logs", r)
if file.is_file():
    file.unlink()
reader = subprocess.Popen([SMI, "-s"], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
reader.stdout.read(1)
reader.stdout.close()
check("a reader that stops early", b"panick" not in reader.stderr.read())

# ---- the live view ----
live = Live("--offline")
pages = {"1": "Board ID", "2": "Core temp", "3": "Training", "4": "Chip manager", "5": "Command", "6": "Overheated", "h": "change the page"}
check("live view starts", "tt-smi" in live.text() and bus_ids[0] in live.text(), live.text())
for key, wanted in pages.items():
    text = live.press(key)
    check(f"page {key}", wanted in text and "Problems:" not in text, text)
    # every line that begins with a border also ends with one
    broken = [line for line in text.splitlines() if line[:1] in "╭│╰" and line[:1] and line[-1:] not in "╮│╯"]
    check(f"page {key}: straight borders", not broken, broken)
live.press("h")
names = live.text().splitlines()[1]
for name, wanted in {"5 Programs": "Command", "3 Memory": "Training"}.items():
    text = live.click(names.index(name) + 2, 1)
    check(f"a click on {name}", wanted in text, text)
live.press("2")
beats = set()
for _ in range(12):
    beats.add(live.text())
    time.sleep(0.25)
check("the numbers move", len(beats) > 2, len(beats))
check("hides the PC", "This PC" not in live.press("c"))
live.press("q")
check("q quits", live.ended() == 0)
live = Live("-c")
check("-c starts without the PC", "This PC" not in live.text() and "Board ID" in live.text())
live.press("\x03", ord("C"), control=True)
check("Ctrl+C quits", live.ended() == 0)
if rested:
    check("the card is still at rest", at_rest())
else:
    print("       (the card was awake before, so whether looking leaves it at rest was not tried)")

if "--reset" in sys.argv:
    users = [p for d in snapshot["processes"] for p in [d["cmdline"]]]
    if users:
        sys.exit(f"no restart: the card is used by {users}")
    live = Live()
    live.press("2")
    heartbeat = lambda: int(json.loads(run(SMI, "-s").stdout)["device_info"][0]["telemetry"]["heartbeat"])
    before = heartbeat()
    began = time.monotonic()
    r = run(SMI, "-r", "0")
    check(f"restart, {time.monotonic() - began:.0f} s", r.returncode == 0 and "Card 0: done" in r.stdout, r)
    check("the firmware began anew", heartbeat() < before, before)
    time.sleep(2)
    text = live.text()
    check("the live view found the card again", "Problems:" not in text and re.search(r"^.*0 +\d+/\d+", text, re.M), text)
    live.press("q")
    check("and quits", live.ended() == 0)
    r = run(INFO, "check")
    check("ttwind-info check", r.returncode == 0, r.stdout)

print("all right" if not failed else f"{failed} wrong")
sys.exit(failed > 0)
