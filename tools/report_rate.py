#!/usr/bin/env python3
"""Measure how often an input device's reports reach this PC.

    python3 tools/report_rate.py [--all] <part of device name> [seconds]
    python3 tools/report_rate.py simagic 10
    python3 tools/report_rate.py heusinkveld 10

Keep the wheel or pedal moving for the whole run: Linux only passes on reports
in which something changed, so a device at rest produces nothing (on Windows,
changed reports are measured by default to match; pass --all to count every
HID report delivered even at rest).

Linux also smooths joystick axes ("fuzz": 255 counts on the wheelbase's
steering axis, 15 on the pedals), which swallows most reports during slow
movement and made a 1 ms device look like a 4 ms one. The fuzz is set to 0 for
the length of the run and put back afterwards.

It prints the gaps between consecutive reports. Plugged straight into the PC
the gaps sit at the device's polling period (1 ms wheelbase, 2 ms pedals);
through the ESP32 they show what the network adds, and how unevenly. Run it
both ways and compare. This measures rate and jitter, not end-to-end delay.

Standard library only: uses /dev/input/event* on Linux and Win32 HID (ctypes)
on Windows.
"""
import os
import struct
import sys
import time


def percentile(sorted_values, p):
    return sorted_values[min(len(sorted_values) - 1, int(len(sorted_values) * p / 100))]


def print_summary(stamps):
    # Gaps over 50 ms are pauses in the movement, not delivery delays.
    gaps = sorted(b - a for a, b in zip(stamps, stamps[1:]) if b - a < 50_000)
    if len(gaps) < 20:
        sys.exit(f"only {len(stamps)} reports: was it moving?")
    moving = sum(gaps) / 1e6
    print(f"reports: {len(stamps)}  ({len(gaps) / moving:.0f} per second while moving)")
    print("gap between reports, ms:")
    for label, p in (("median", 50), ("90%", 90), ("99%", 99), ("99.9%", 99.9)):
        print(f"  {label:>6}  {percentile(gaps, p) / 1000:.2f}")
    print(f"  {'max':>6}  {gaps[-1] / 1000:.2f}")


def run_linux(needle, secs):
    import fcntl
    import glob
    import select

    event_fmt = struct.Struct("llHHi")  # struct input_event on 64-bit Linux
    ev_syn = 0
    absinfo = struct.Struct("6i")       # value, minimum, maximum, fuzz, flat, resolution
    abs_axes = 0x40

    def _ioc(direction, number):
        return (direction << 30) | (absinfo.size << 16) | (ord("E") << 8) | number

    def get_abs(fd, axis):
        buf = bytearray(absinfo.size)
        fcntl.ioctl(fd, _ioc(2, 0x40 + axis), buf)      # EVIOCGABS
        return list(absinfo.unpack(buf))

    def set_abs(fd, axis, info):
        fcntl.ioctl(fd, _ioc(1, 0xC0 + axis), absinfo.pack(*info))  # EVIOCSABS

    def clear_fuzz(fd):
        saved = {}
        for axis in range(abs_axes):
            try:
                info = get_abs(fd, axis)
            except OSError:
                continue
            if info[1] != info[2] and info[3] != 0:
                saved[axis] = info[3]
                info[3] = 0
                set_abs(fd, axis, info)
        return saved

    def restore_fuzz(fd, saved):
        for axis, fuzz in saved.items():
            info = get_abs(fd, axis)
            info[3] = fuzz
            set_abs(fd, axis, info)

    node, name = None, None
    for path in sorted(glob.glob("/sys/class/input/event*")):
        try:
            cand = open(f"{path}/device/name").read().strip()
        except OSError:
            continue
        if needle.lower() in cand.lower():
            node, name = f"/dev/input/{os.path.basename(path)}", cand
            break
    if node is None:
        sys.exit(f"no input device with '{needle}' in its name")

    fd = os.open(node, os.O_RDWR | os.O_NONBLOCK)
    saved = clear_fuzz(fd)
    print(f"{name} ({node}): keep it moving for {secs:.0f} s ...", flush=True)

    stamps = []
    try:
        end = time.time() + secs
        while time.time() < end:
            if not select.select([fd], [], [], 0.2)[0]:
                continue
            data = os.read(fd, event_fmt.size * 256)
            for off in range(0, len(data) - event_fmt.size + 1, event_fmt.size):
                sec, usec, kind, code, _ = event_fmt.unpack_from(data, off)
                if kind == ev_syn and code == 0:
                    stamps.append(sec * 1_000_000 + usec)
    finally:
        restore_fuzz(fd, saved)
        os.close(fd)

    return stamps


def run_windows(needle, secs, count_all):
    import ctypes
    from ctypes import wintypes

    hid = ctypes.WinDLL("hid", use_last_error=True)
    setupapi = ctypes.WinDLL("setupapi", use_last_error=True)
    cfgmgr32 = ctypes.WinDLL("cfgmgr32", use_last_error=True)
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)

    INVALID_HANDLE_VALUE = ctypes.c_void_p(-1).value
    DIGCF_PRESENT = 0x02
    DIGCF_DEVICEINTERFACE = 0x10
    GENERIC_READ = 0x80000000
    FILE_SHARE_READ = 0x01
    FILE_SHARE_WRITE = 0x02
    OPEN_EXISTING = 3
    FILE_FLAG_OVERLAPPED = 0x40000000
    ERROR_IO_PENDING = 997
    WAIT_OBJECT_0 = 0
    WAIT_TIMEOUT = 0x102

    class GUID(ctypes.Structure):
        _fields_ = [
            ("Data1", wintypes.DWORD),
            ("Data2", wintypes.WORD),
            ("Data3", wintypes.WORD),
            ("Data4", wintypes.BYTE * 8),
        ]

    class DEVPROPKEY(ctypes.Structure):
        _fields_ = [
            ("fmtid", GUID),
            ("pid", wintypes.ULONG),
        ]

    class SP_DEVINFO_DATA(ctypes.Structure):
        _fields_ = [
            ("cbSize", wintypes.DWORD),
            ("ClassGuid", GUID),
            ("DevInst", wintypes.DWORD),
            ("Reserved", ctypes.c_size_t),
        ]

    class SP_DEVICE_INTERFACE_DATA(ctypes.Structure):
        _fields_ = [
            ("cbSize", wintypes.DWORD),
            ("InterfaceClassGuid", GUID),
            ("Flags", wintypes.DWORD),
            ("Reserved", ctypes.c_size_t),
        ]

    class HIDD_ATTRIBUTES(ctypes.Structure):
        _fields_ = [
            ("Size", wintypes.ULONG),
            ("VendorID", wintypes.USHORT),
            ("ProductID", wintypes.USHORT),
            ("VersionNumber", wintypes.USHORT),
        ]

    class HIDP_CAPS(ctypes.Structure):
        _fields_ = [
            ("Usage", wintypes.USHORT),
            ("UsagePage", wintypes.USHORT),
            ("InputReportByteLength", wintypes.USHORT),
            ("OutputReportByteLength", wintypes.USHORT),
            ("FeatureReportByteLength", wintypes.USHORT),
            ("Reserved", wintypes.USHORT * 17),
            ("NumberLinkCollectionNodes", wintypes.USHORT),
            ("NumberInputButtonCaps", wintypes.USHORT),
            ("NumberInputValueCaps", wintypes.USHORT),
            ("NumberInputDataIndices", wintypes.USHORT),
            ("NumberOutputButtonCaps", wintypes.USHORT),
            ("NumberOutputValueCaps", wintypes.USHORT),
            ("NumberOutputDataIndices", wintypes.USHORT),
            ("NumberFeatureButtonCaps", wintypes.USHORT),
            ("NumberFeatureValueCaps", wintypes.USHORT),
            ("NumberFeatureDataIndices", wintypes.USHORT),
        ]

    class OVERLAPPED(ctypes.Structure):
        _fields_ = [
            ("Internal", ctypes.c_size_t),
            ("InternalHigh", ctypes.c_size_t),
            ("Offset", wintypes.DWORD),
            ("OffsetHigh", wintypes.DWORD),
            ("hEvent", wintypes.HANDLE),
        ]

    hid.HidD_GetHidGuid.argtypes = [ctypes.POINTER(GUID)]
    setupapi.SetupDiGetClassDevsW.argtypes = [ctypes.POINTER(GUID), wintypes.LPCWSTR, wintypes.HWND, wintypes.DWORD]
    setupapi.SetupDiGetClassDevsW.restype = wintypes.HANDLE
    setupapi.SetupDiEnumDeviceInterfaces.argtypes = [
        wintypes.HANDLE, ctypes.c_void_p, ctypes.POINTER(GUID), wintypes.DWORD,
        ctypes.POINTER(SP_DEVICE_INTERFACE_DATA),
    ]
    setupapi.SetupDiEnumDeviceInterfaces.restype = wintypes.BOOL
    setupapi.SetupDiGetDeviceInterfaceDetailW.argtypes = [
        wintypes.HANDLE, ctypes.POINTER(SP_DEVICE_INTERFACE_DATA), ctypes.c_void_p,
        wintypes.DWORD, ctypes.POINTER(wintypes.DWORD), ctypes.POINTER(SP_DEVINFO_DATA),
    ]
    setupapi.SetupDiGetDeviceInterfaceDetailW.restype = wintypes.BOOL
    setupapi.SetupDiDestroyDeviceInfoList.argtypes = [wintypes.HANDLE]

    cfgmgr32.CM_Get_Parent.argtypes = [ctypes.POINTER(wintypes.DWORD), wintypes.DWORD, wintypes.ULONG]
    cfgmgr32.CM_Get_Parent.restype = wintypes.DWORD
    cfgmgr32.CM_Get_DevNode_PropertyW.argtypes = [
        wintypes.DWORD, ctypes.POINTER(DEVPROPKEY), ctypes.POINTER(wintypes.ULONG),
        ctypes.c_void_p, ctypes.POINTER(wintypes.ULONG), wintypes.ULONG,
    ]
    cfgmgr32.CM_Get_DevNode_PropertyW.restype = wintypes.DWORD

    DEVPKEY_BusReportedDeviceDesc = DEVPROPKEY(
        GUID(0x540B947E, 0x8B40, 0x45BC, (wintypes.BYTE * 8)(0xA8, 0xA2, 0x6A, 0x0B, 0x89, 0x4C, 0xBD, 0xA2)),
        4,
    )

    def get_bus_desc(dev_inst):
        cur = wintypes.DWORD(dev_inst)
        for _ in range(3):
            ptype = wintypes.ULONG(0)
            psize = wintypes.ULONG(256)
            pbuf = ctypes.create_unicode_buffer(128)
            if cfgmgr32.CM_Get_DevNode_PropertyW(
                cur.value, ctypes.byref(DEVPKEY_BusReportedDeviceDesc),
                ctypes.byref(ptype), pbuf, ctypes.byref(psize), 0
            ) == 0 and pbuf.value.strip():
                return pbuf.value.strip()
            parent = wintypes.DWORD(0)
            if cfgmgr32.CM_Get_Parent(ctypes.byref(parent), cur.value, 0) != 0:
                break
            cur = parent
        return ""

    kernel32.CreateFileW.argtypes = [
        wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p,
        wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE,
    ]
    kernel32.CreateFileW.restype = wintypes.HANDLE
    kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
    kernel32.CreateEventW.argtypes = [ctypes.c_void_p, wintypes.BOOL, wintypes.BOOL, wintypes.LPCWSTR]
    kernel32.CreateEventW.restype = wintypes.HANDLE
    kernel32.ResetEvent.argtypes = [wintypes.HANDLE]
    kernel32.ReadFile.argtypes = [
        wintypes.HANDLE, ctypes.c_void_p, wintypes.DWORD,
        ctypes.POINTER(wintypes.DWORD), ctypes.POINTER(OVERLAPPED),
    ]
    kernel32.ReadFile.restype = wintypes.BOOL
    kernel32.GetOverlappedResult.argtypes = [
        wintypes.HANDLE, ctypes.POINTER(OVERLAPPED), ctypes.POINTER(wintypes.DWORD), wintypes.BOOL,
    ]
    kernel32.GetOverlappedResult.restype = wintypes.BOOL
    kernel32.WaitForMultipleObjects.argtypes = [
        wintypes.DWORD, ctypes.POINTER(wintypes.HANDLE), wintypes.BOOL, wintypes.DWORD,
    ]
    kernel32.WaitForMultipleObjects.restype = wintypes.DWORD
    kernel32.CancelIo.argtypes = [wintypes.HANDLE]

    hid.HidD_GetManufacturerString.argtypes = [wintypes.HANDLE, ctypes.c_void_p, wintypes.ULONG]
    hid.HidD_GetManufacturerString.restype = wintypes.BOOLEAN
    hid.HidD_GetProductString.argtypes = [wintypes.HANDLE, ctypes.c_void_p, wintypes.ULONG]
    hid.HidD_GetProductString.restype = wintypes.BOOLEAN
    hid.HidD_GetAttributes.argtypes = [wintypes.HANDLE, ctypes.POINTER(HIDD_ATTRIBUTES)]
    hid.HidD_GetAttributes.restype = wintypes.BOOLEAN
    hid.HidD_GetPreparsedData.argtypes = [wintypes.HANDLE, ctypes.POINTER(ctypes.c_void_p)]
    hid.HidD_GetPreparsedData.restype = wintypes.BOOLEAN
    hid.HidD_FreePreparsedData.argtypes = [ctypes.c_void_p]
    hid.HidP_GetCaps.argtypes = [ctypes.c_void_p, ctypes.POINTER(HIDP_CAPS)]
    hid.HidP_GetCaps.restype = wintypes.LONG
    hid.HidD_SetNumInputBuffers.argtypes = [wintypes.HANDLE, wintypes.ULONG]
    hid.HidD_SetNumInputBuffers.restype = wintypes.BOOLEAN

    guid = GUID()
    hid.HidD_GetHidGuid(ctypes.byref(guid))
    dev_info = setupapi.SetupDiGetClassDevsW(
        ctypes.byref(guid), None, None, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE
    )
    if dev_info == INVALID_HANDLE_VALUE:
        sys.exit("SetupDiGetClassDevsW failed")

    candidates = []
    cb_header = 8 if ctypes.sizeof(ctypes.c_void_p) == 8 else 6
    try:
        idx = 0
        while True:
            if_data = SP_DEVICE_INTERFACE_DATA()
            if_data.cbSize = ctypes.sizeof(SP_DEVICE_INTERFACE_DATA)
            if not setupapi.SetupDiEnumDeviceInterfaces(dev_info, None, ctypes.byref(guid), idx, ctypes.byref(if_data)):
                break
            idx += 1

            req_size = wintypes.DWORD(0)
            setupapi.SetupDiGetDeviceInterfaceDetailW(dev_info, ctypes.byref(if_data), None, 0, ctypes.byref(req_size), None)
            if req_size.value == 0:
                continue
            detail_buf = ctypes.create_string_buffer(req_size.value)
            struct.pack_into("I", detail_buf, 0, cb_header)
            dev_data = SP_DEVINFO_DATA(cbSize=ctypes.sizeof(SP_DEVINFO_DATA))
            if not setupapi.SetupDiGetDeviceInterfaceDetailW(
                dev_info, ctypes.byref(if_data), detail_buf, req_size.value, None, ctypes.byref(dev_data)
            ):
                continue
            dev_path = ctypes.wstring_at(ctypes.addressof(detail_buf) + 4)
            bus_desc = get_bus_desc(dev_data.DevInst)

            h = kernel32.CreateFileW(dev_path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, None, OPEN_EXISTING, 0, None)
            if h == INVALID_HANDLE_VALUE:
                continue
            try:
                attr = HIDD_ATTRIBUTES(Size=ctypes.sizeof(HIDD_ATTRIBUTES))
                vid_pid = ""
                if hid.HidD_GetAttributes(h, ctypes.byref(attr)):
                    vid_pid = f"{attr.VendorID:04x}:{attr.ProductID:04x}"
                pp = ctypes.c_void_p()
                in_len, upage, usage = 0, 0, 0
                if hid.HidD_GetPreparsedData(h, ctypes.byref(pp)):
                    caps = HIDP_CAPS()
                    if hid.HidP_GetCaps(pp, ctypes.byref(caps)) == 0x00110000:  # HIDP_STATUS_SUCCESS
                        in_len = caps.InputReportByteLength
                        upage = caps.UsagePage
                        usage = caps.Usage
                    hid.HidD_FreePreparsedData(pp)

                label = " ".join(p for p in (bus_desc, vid_pid) if p).strip()
                if in_len > 0 and (needle.lower() in label.lower() or needle.lower() in dev_path.lower()):
                    is_joy = 1 if (upage == 0x01 and usage in (0x04, 0x05, 0x08)) else 0
                    candidates.append(((is_joy, in_len), dev_path, label, in_len))
            finally:
                kernel32.CloseHandle(h)
    finally:
        setupapi.SetupDiDestroyDeviceInfoList(dev_info)

    if not candidates:
        sys.exit(f"no HID input device with '{needle}' in its name or VID:PID")

    candidates.sort(key=lambda c: c[0], reverse=True)
    _, dev_path, label, report_len = candidates[0]

    h = kernel32.CreateFileW(
        dev_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
        None, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, None
    )
    if h == INVALID_HANDLE_VALUE:
        sys.exit(f"could not open {label} ({ctypes.get_last_error()})")

    hid.HidD_SetNumInputBuffers(h, 128)
    mode_msg = "measuring all HID reports" if count_all else "keep it moving"
    print(f"{label} (report {report_len} B): {mode_msg} for {secs:.0f} s ...", flush=True)

    num_slots = 4
    bufs = [(ctypes.c_ubyte * report_len)() for _ in range(num_slots)]
    ovs = [OVERLAPPED() for _ in range(num_slots)]
    events = (wintypes.HANDLE * num_slots)()

    def submit_slot(i):
        kernel32.ResetEvent(events[i])
        ovs[i].Offset = 0
        ovs[i].OffsetHigh = 0
        got = wintypes.DWORD(0)
        ok = kernel32.ReadFile(h, bufs[i], report_len, ctypes.byref(got), ctypes.byref(ovs[i]))
        if not ok and ctypes.get_last_error() != ERROR_IO_PENDING:
            return False
        return True

    stamps = []
    prev = None
    next_slot = 0
    try:
        for i in range(num_slots):
            events[i] = kernel32.CreateEventW(None, True, False, None)
            ovs[i].hEvent = events[i]
            submit_slot(i)

        end = time.perf_counter() + secs
        while time.perf_counter() < end:
            # Drain slots in strict submission ring order when possible
            rc = kernel32.WaitForMultipleObjects(num_slots, events, False, 200)
            if rc == WAIT_TIMEOUT:
                continue
            if not (WAIT_OBJECT_0 <= rc < WAIT_OBJECT_0 + num_slots):
                break
            for _ in range(num_slots):
                got = wintypes.DWORD(0)
                if not kernel32.GetOverlappedResult(h, ctypes.byref(ovs[next_slot]), ctypes.byref(got), False):
                    break
                stamp_us = time.perf_counter_ns() // 1000
                raw = bytes(bufs[next_slot][:got.value])
                submit_slot(next_slot)
                next_slot = (next_slot + 1) % num_slots
                if count_all or raw != prev:
                    stamps.append(stamp_us)
                    prev = raw
    finally:
        kernel32.CancelIo(h)
        for i in range(num_slots):
            if events[i]:
                kernel32.CloseHandle(events[i])
        kernel32.CloseHandle(h)

    return stamps


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    count_all = "--all" in sys.argv[1:]
    if len(args) < 1:
        sys.exit(__doc__)
    needle = args[0]
    secs = float(args[1]) if len(args) > 1 else 10
    if sys.platform == "win32":
        stamps = run_windows(needle, secs, count_all)
    else:
        stamps = run_linux(needle, secs)
    print_summary(stamps)


if __name__ == "__main__":
    main()
