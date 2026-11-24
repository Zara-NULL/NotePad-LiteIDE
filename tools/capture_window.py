#!/usr/bin/env python3
"""DPI-aware window capture for NotePad-LiteIDE visual verification.

Renders the application window with PrintWindow(PW_RENDERFULLCONTENT) into a
bitmap and saves it as PNG. This captures only our own window (never the
desktop), so it is safe to run while other applications are in the foreground.

Usage:
  python tools/capture_window.py --out docs/screenshots/app.png
  python tools/capture_window.py --out shot.png --file samples/hello.cpp --smoke-ms 4000
  python tools/capture_window.py --out shot.png --smoke-ms 3000 --scale 150
"""
import argparse
import ctypes
import ctypes.wintypes as wt
import os
import subprocess
import sys
import time

from PIL import Image


def set_dpi_awareness():
    user32 = ctypes.windll.user32
    try:
        # DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
        if user32.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4)):
            return "permonitorv2"
    except Exception:
        pass
    try:
        if user32.SetProcessDPIAware():
            return "system"
    except Exception:
        pass
    return "none"


def find_window(pid, timeout_s):
    user32 = ctypes.windll.user32
    found = []

    @ctypes.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)
    def enum_proc(hwnd, _lparam):
        owner_pid = wt.DWORD()
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(owner_pid))
        if owner_pid.value == pid and user32.IsWindowVisible(hwnd):
            found.append(hwnd)
            return False
        return True

    deadline = time.time() + timeout_s
    while time.time() < deadline and not found:
        user32.EnumWindows(enum_proc, 0)
        if not found:
            time.sleep(0.05)
    return found[0] if found else None


def find_window_by_class(pid, class_substring, timeout_s):
    """Find a visible top-level window of our own process by class-name substring.

    Used for the themed popup menu windows: they are separate WS_POPUP windows so
    PrintWindow on the main window cannot include them.
    """
    user32 = ctypes.windll.user32
    found = []
    lowered = class_substring.lower()

    @ctypes.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)
    def enum_proc(hwnd, _lparam):
        owner_pid = wt.DWORD()
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(owner_pid))
        if owner_pid.value != pid or not user32.IsWindowVisible(hwnd):
            return True
        buffer = ctypes.create_unicode_buffer(256)
        user32.GetClassNameW(hwnd, buffer, 256)
        if lowered in buffer.value.lower():
            found.append(hwnd)
            return False
        return True

    deadline = time.time() + timeout_s
    while time.time() < deadline and not found:
        user32.EnumWindows(enum_proc, 0)
        if not found:
            time.sleep(0.05)
    return found[0] if found else None


def click_client_dip(hwnd, spec):
    """Post a synthetic left click at DIP client coordinates (x,y)."""
    user32 = ctypes.windll.user32
    try:
        x_dip, y_dip = (float(part) for part in spec.split(",", 1))
    except ValueError:
        print(f"CLICK SKIPPED invalid --click {spec!r}")
        return
    dpi = 96
    try:
        dpi = user32.GetDpiForWindow(hwnd) or 96
    except Exception:
        pass
    scale = dpi / 96.0
    x = int(round(x_dip * scale))
    y = int(round(y_dip * scale))
    lparam = (y << 16) | (x & 0xFFFF)
    user32.PostMessageW(hwnd, 0x0200, 0, lparam)  # WM_MOUSEMOVE
    user32.PostMessageW(hwnd, 0x0201, 1, lparam)  # WM_LBUTTONDOWN (MK_LBUTTON)
    user32.PostMessageW(hwnd, 0x0202, 0, lparam)  # WM_LBUTTONUP
    print(f"CLICKED client=({x_dip},{y_dip}) dip scale={scale:.2f}")


def capture(hwnd, out_path):
    user32 = ctypes.windll.user32
    gdi32 = ctypes.windll.gdi32

    rect = wt.RECT()
    if not user32.GetWindowRect(hwnd, ctypes.byref(rect)):
        raise RuntimeError("GetWindowRect failed")
    width = rect.right - rect.left
    height = rect.bottom - rect.top
    if width <= 0 or height <= 0:
        raise RuntimeError(f"invalid window size {width}x{height}")

    hdc_screen = user32.GetDC(hwnd)
    hdc_mem = gdi32.CreateCompatibleDC(hdc_screen)
    bmp = gdi32.CreateCompatibleBitmap(hdc_screen, width, height)
    gdi32.SelectObject(hdc_mem, bmp)
    # PW_RENDERFULLCONTENT = 2 (renders DWM-composited content offscreen)
    ok = user32.PrintWindow(hwnd, hdc_mem, 2)
    if not ok:
        ok = user32.PrintWindow(hwnd, hdc_mem, 0)

    class BITMAPINFOHEADER(ctypes.Structure):
        _fields_ = [
            ("biSize", wt.DWORD),
            ("biWidth", wt.LONG),
            ("biHeight", wt.LONG),
            ("biPlanes", wt.WORD),
            ("biBitCount", wt.WORD),
            ("biCompression", wt.DWORD),
            ("biSizeImage", wt.DWORD),
            ("biXPelsPerMeter", wt.LONG),
            ("biYPelsPerMeter", wt.LONG),
            ("biClrUsed", wt.DWORD),
            ("biClrImportant", wt.DWORD),
        ]

    bi = BITMAPINFOHEADER()
    bi.biSize = ctypes.sizeof(BITMAPINFOHEADER)
    bi.biWidth = width
    bi.biHeight = -height  # top-down
    bi.biPlanes = 1
    bi.biBitCount = 32
    bi.biCompression = 0  # BI_RGB

    buffer_size = width * height * 4
    buffer = (ctypes.c_ubyte * buffer_size)()
    got = gdi32.GetDIBits(hdc_mem, bmp, 0, height, buffer, ctypes.byref(bi), 0)

    gdi32.DeleteObject(bmp)
    gdi32.DeleteDC(hdc_mem)
    user32.ReleaseDC(hwnd, hdc_screen)

    if got == 0:
        raise RuntimeError("GetDIBits failed")

    image = Image.frombuffer("RGBA", (width, height), bytes(buffer), "raw", "BGRA", 0, 1)
    image = image.convert("RGB")
    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    image.save(out_path)
    return width, height, ok


def image_is_blank(path):
    """Detect an all-one-colour capture (PrintWindow raced the first paint)."""
    try:
        with Image.open(path) as image:
            extrema = image.convert("L").getextrema()
            return extrema[1] - extrema[0] <= 2
    except Exception:
        return True


def capture_settled(hwnd, out_path, attempts=4, settle_s=0.6):
    """Capture with retries while the window has not painted real content yet."""
    result = None
    for attempt in range(attempts):
        result = capture(hwnd, out_path)
        if not image_is_blank(out_path):
            return result
        time.sleep(settle_s)
    return result


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--exe", default="build/release/Release/NotePadLiteIDE.exe")
    parser.add_argument("--file", default="")
    parser.add_argument("--out", default="docs/screenshots/app.png")
    parser.add_argument("--smoke-ms", type=int, default=4000)
    parser.add_argument("--delay-ms", type=int, default=1500)
    parser.add_argument("--timeout-s", type=float, default=15.0)
    parser.add_argument("--extra", action="append", default=[],
                        help="extra application arguments (repeatable)")
    parser.add_argument("--env", action="append", default=[],
                        help="extra environment variables KEY=VALUE (repeatable)")
    parser.add_argument("--no-hwnd-renderer", action="store_true",
                        help="do not force NPIDE_RENDERER=hwnd (DirectComposition content "
                             "usually cannot be captured via PrintWindow)")
    parser.add_argument("--popup-class", default="",
                        help="also capture a same-process popup window whose class name "
                             "contains this substring (e.g. ThemedPopupMenu); saved next to "
                             "--out with a -popup suffix")
    parser.add_argument("--click", default="",
                        help="click inside the main window before capture, in DIP client "
                             "coordinates 'x,y' (used to open themed popup menus)")
    args = parser.parse_args()

    awareness = set_dpi_awareness()
    command = [args.exe, "--smoke", str(args.smoke_ms)]
    if args.file:
        command.append(args.file)
    command.extend(args.extra)

    environment = os.environ.copy()
    # PrintWindow cannot read a DirectComposition swap chain reliably, so the
    # visual-regression harness forces the HWND render target fallback unless
    # the caller explicitly wants the production (Mica) renderer.
    if not args.no_hwnd_renderer:
        environment["NPIDE_RENDERER"] = "hwnd"
    for entry in args.env:
        key, _, value = entry.partition("=")
        environment[key] = value

    proc = subprocess.Popen(command, env=environment)
    try:
        hwnd = find_window(proc.pid, args.timeout_s)
        if hwnd is None:
            raise RuntimeError("application window never appeared")
        time.sleep(args.delay_ms / 1000.0)
        if args.click:
            click_client_dip(hwnd, args.click)
            time.sleep(0.35)
        width, height, ok = capture_settled(hwnd, args.out)
        print(f"CAPTURED {args.out} {width}x{height} printwindow={ok} dpi={awareness}")
        if args.popup_class:
            popup = find_window_by_class(proc.pid, args.popup_class, args.timeout_s)
            if popup is not None:
                stem, ext = os.path.splitext(args.out)
                popup_out = f"{stem}-popup{ext}"
                pw, ph, pok = capture_settled(popup, popup_out)
                print(f"CAPTURED {popup_out} {pw}x{ph} printwindow={pok} dpi={awareness}")
            else:
                print(f"POPUP NOT FOUND class~={args.popup_class}")
    finally:
        try:
            proc.wait(timeout=8)
        except subprocess.TimeoutExpired:
            proc.terminate()
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
        print(f"EXITCODE {proc.returncode}")


if __name__ == "__main__":
    main()
