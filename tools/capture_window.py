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


def wheel_client_dip(hwnd, spec):
    """Post N mouse-wheel notches at DIP client coordinates 'x,y,notches'."""
    user32 = ctypes.windll.user32
    try:
        x_dip, y_dip, notches = (float(part) for part in spec.split(",", 2))
    except ValueError:
        print(f"WHEEL SKIPPED invalid --wheel {spec!r}")
        return
    dpi = 96
    try:
        dpi = user32.GetDpiForWindow(hwnd) or 96
    except Exception:
        pass
    scale = dpi / 96.0
    x = int(round(x_dip * scale))
    y = int(round(y_dip * scale))
    client = wt.POINT(x, y)
    user32.ClientToScreen(hwnd, ctypes.byref(client))
    lparam = ((client.y & 0xFFFF) << 16) | (client.x & 0xFFFF)
    count = int(notches)
    for _ in range(abs(count)):
        delta = 120 if count > 0 else -120
        user32.PostMessageW(hwnd, 0x020A, ((delta & 0xFFFF) << 16), lparam)  # WM_MOUSEWHEEL
        time.sleep(0.05)
    print(f"WHEELED client=({x_dip},{y_dip}) notches={count}")


def press_key(hwnd, spec):
    """Post a WM_KEYDOWN/WM_KEYUP pair to the main window (virtual-key code)."""
    user32 = ctypes.windll.user32
    try:
        vk = int(spec, 0)
    except ValueError:
        print(f"KEY SKIPPED invalid virtual key {spec!r}")
        return
    user32.SetForegroundWindow(hwnd)
    user32.PostMessageW(hwnd, 0x0100, vk, 0)  # WM_KEYDOWN
    user32.PostMessageW(hwnd, 0x0101, vk, 0)  # WM_KEYUP
    print(f"KEY vk={vk}")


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
                        help="accepted for backward compatibility; since v1.4.5 the "
                             "DirectComposition/Mica backend no longer exists and the "
                             "HwndRenderTarget backend is always used")
    parser.add_argument("--popup-class", default="",
                        help="also capture a same-process popup window whose class name "
                             "contains this substring (e.g. ThemedPopupMenu); saved next to "
                             "--out with a -popup suffix")
    parser.add_argument("--popup-wheel", type=int, default=0,
                        help="after capturing a popup, post this many wheel notches to it "
                             "(positive = scroll up) and capture a second -popup-scrolled image")
    parser.add_argument("--close-popup", action="store_true",
                        help="post WM_CLOSE to the captured popup after saving it (needed for "
                             "modal dialogs such as the shortcut map, which otherwise keep the "
                             "application in a nested message loop)")
    parser.add_argument("--popup-delay-ms", type=int, default=400,
                        help="extra settle delay before capturing the popup window")
    parser.add_argument("--key", action="append", default=[],
                        help="post a WM_KEYDOWN/WM_KEYUP for this virtual-key code "
                             "(decimal or 0xHEX) after clicks/wheels, e.g. 34 = VK_NEXT")
    parser.add_argument("--wheel", action="append", default=[],
                        help="post N wheel notches to the main window before capture, in DIP "
                             "client coordinates 'x,y,notches' (repeatable) - used to verify "
                             "folded-list scrolling renders code instead of a blank viewport")
    parser.add_argument("--window-class", default="",
                        help="find the main window by class-name substring instead of the "
                             "first visible top-level window (v1.3.0: required when a modal "
                             "popup such as NoteIDE.ShortcutMap is also visible)")
    parser.add_argument("--click", action="append", default=[],
                        help="click inside the main window before capture, in DIP client "
                             "coordinates 'x,y' (repeatable, e.g. open a settings sub-page "
                             "then a dropdown)")
    args = parser.parse_args()

    awareness = set_dpi_awareness()
    command = [args.exe, "--smoke", str(args.smoke_ms)]
    if args.file:
        command.append(args.file)
    command.extend(args.extra)

    environment = os.environ.copy()
    # v1.4.5: the DirectComposition/Mica backend was removed, so the product is
    # always on HwndRenderTarget and there is no renderer switch to force. The
    # legacy flag is kept as a no-op for existing capture scripts.
    _ = args.no_hwnd_renderer
    for entry in args.env:
        key, _, value = entry.partition("=")
        environment[key] = value

    proc = subprocess.Popen(command, env=environment)
    try:
        if args.window_class:
            hwnd = find_window_by_class(proc.pid, args.window_class, args.timeout_s)
        else:
            hwnd = find_window(proc.pid, args.timeout_s)
        if hwnd is None:
            raise RuntimeError("application window never appeared")
        time.sleep(args.delay_ms / 1000.0)
        for spec in args.click:
            click_client_dip(hwnd, spec)
            time.sleep(0.35)
        for spec in args.wheel:
            wheel_client_dip(hwnd, spec)
            time.sleep(0.25)
        for spec in args.key:
            press_key(hwnd, spec)
            time.sleep(0.20)
        width, height, ok = capture_settled(hwnd, args.out)
        print(f"CAPTURED {args.out} {width}x{height} printwindow={ok} dpi={awareness}")
        if args.popup_class:
            popup = find_window_by_class(proc.pid, args.popup_class, args.timeout_s)
            if popup is not None:
                if args.popup_delay_ms > 0:
                    time.sleep(args.popup_delay_ms / 1000.0)
                stem, ext = os.path.splitext(args.out)
                popup_out = f"{stem}-popup{ext}"
                pw, ph, pok = capture_settled(popup, popup_out)
                print(f"CAPTURED {popup_out} {pw}x{ph} printwindow={pok} dpi={awareness}")
                if args.popup_wheel:
                    user32 = ctypes.windll.user32
                    rect = wt.RECT()
                    if user32.GetWindowRect(popup, ctypes.byref(rect)):
                        wheel_x = (rect.left + rect.right) // 2
                        wheel_y = (rect.top + rect.bottom) // 2
                    else:
                        wheel_x, wheel_y = 0, 0
                    wheel_lparam = ((wheel_y & 0xFFFF) << 16) | (wheel_x & 0xFFFF)
                    for _ in range(abs(args.popup_wheel)):
                        delta = 120 if args.popup_wheel > 0 else -120
                        user32.PostMessageW(popup, 0x020A, (delta & 0xFFFF) << 16,
                                            wheel_lparam)  # WM_MOUSEWHEEL
                        time.sleep(0.04)
                    time.sleep(0.3)
                    scrolled_out = f"{stem}-popup-scrolled{ext}"
                    pw2, ph2, pok2 = capture_settled(popup, scrolled_out)
                    print(f"CAPTURED {scrolled_out} {pw2}x{ph2} printwindow={pok2} "
                          f"wheel={args.popup_wheel}")
                if args.close_popup:
                    user32 = ctypes.windll.user32
                    user32.PostMessageW(popup, 0x0010, 0, 0)  # WM_CLOSE
                    deadline = time.time() + 4.0
                    while time.time() < deadline and user32.IsWindow(popup):
                        time.sleep(0.05)
                    print(f"POPUP CLOSED closed={not user32.IsWindow(popup)}")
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
