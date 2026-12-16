# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""Pure-stdlib full-duplex overlapped Windows serial port wrapper (Kernel32 + WinMM)."""

from __future__ import annotations

import ctypes
import os
import threading
import time
from typing import Optional

if os.name == "nt":
    from ctypes import wintypes

    GENERIC_READ = 0x80000000
    GENERIC_WRITE = 0x40000000
    OPEN_EXISTING = 3
    FILE_FLAG_OVERLAPPED = 0x40000000
    INVALID_HANDLE_VALUE = ctypes.c_void_p(-1).value
    PURGE_TXABORT = 0x0001
    PURGE_RXABORT = 0x0002
    PURGE_TXCLEAR = 0x0004
    PURGE_RXCLEAR = 0x0008
    MAXDWORD = 0xFFFFFFFF
    EV_RXCHAR = 1
    WAIT_TIMEOUT = 258
    RX_IDLE_MS = 20
    MAX_SYNC_RX_SPINS = 4
    ERROR_IO_PENDING = 997
    ERROR_OPERATION_ABORTED = 995
    SETRTS = 3
    CLRRTS = 4
    SETDTR = 5
    CLRDTR = 6

    class DCB(ctypes.Structure):
        _fields_ = [
            ("DCBlength", wintypes.DWORD),
            ("BaudRate", wintypes.DWORD),
            ("fBinary", wintypes.DWORD, 1),
            ("fParity", wintypes.DWORD, 1),
            ("fOutxCtsFlow", wintypes.DWORD, 1),
            ("fOutxDsrFlow", wintypes.DWORD, 1),
            ("fDtrControl", wintypes.DWORD, 2),
            ("fDsrSensitivity", wintypes.DWORD, 1),
            ("fTXContinueOnXoff", wintypes.DWORD, 1),
            ("fOutX", wintypes.DWORD, 1),
            ("fInX", wintypes.DWORD, 1),
            ("fErrorChar", wintypes.DWORD, 1),
            ("fNull", wintypes.DWORD, 1),
            ("fRtsControl", wintypes.DWORD, 2),
            ("fAbortOnError", wintypes.DWORD, 1),
            ("fDummy2", wintypes.DWORD, 17),
            ("wReserved", wintypes.WORD),
            ("XonLim", wintypes.WORD),
            ("XoffLim", wintypes.WORD),
            ("ByteSize", wintypes.BYTE),
            ("Parity", wintypes.BYTE),
            ("StopBits", wintypes.BYTE),
            ("XonChar", ctypes.c_char),
            ("XoffChar", ctypes.c_char),
            ("ErrorChar", ctypes.c_char),
            ("EofChar", ctypes.c_char),
            ("EvtChar", ctypes.c_char),
            ("wReserved1", wintypes.WORD),
        ]

    class COMMTIMEOUTS(ctypes.Structure):
        _fields_ = [
            ("ReadIntervalTimeout", wintypes.DWORD),
            ("ReadTotalTimeoutMultiplier", wintypes.DWORD),
            ("ReadTotalTimeoutConstant", wintypes.DWORD),
            ("WriteTotalTimeoutMultiplier", wintypes.DWORD),
            ("WriteTotalTimeoutConstant", wintypes.DWORD),
        ]

    class OVERLAPPED(ctypes.Structure):
        _fields_ = [
            ("Internal", ctypes.c_size_t),
            ("InternalHigh", ctypes.c_size_t),
            ("Offset", wintypes.DWORD),
            ("OffsetHigh", wintypes.DWORD),
            ("hEvent", wintypes.HANDLE),
        ]

    class COMSTAT(ctypes.Structure):
        _fields_ = [
            ("fCtsHold", wintypes.DWORD, 1),
            ("fDsrHold", wintypes.DWORD, 1),
            ("fRlsdHold", wintypes.DWORD, 1),
            ("fXoffHold", wintypes.DWORD, 1),
            ("fXoffSent", wintypes.DWORD, 1),
            ("fEof", wintypes.DWORD, 1),
            ("fTxim", wintypes.DWORD, 1),
            ("fReserved", wintypes.DWORD, 25),
            ("cbInQue", wintypes.DWORD),
            ("cbOutQue", wintypes.DWORD),
        ]

    _k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    _k32.CreateFileW.argtypes = [
        wintypes.LPCWSTR,
        wintypes.DWORD,
        wintypes.DWORD,
        ctypes.c_void_p,
        wintypes.DWORD,
        wintypes.DWORD,
        wintypes.HANDLE,
    ]
    _k32.CreateFileW.restype = wintypes.HANDLE
    _k32.CloseHandle.argtypes = [wintypes.HANDLE]
    _k32.CloseHandle.restype = wintypes.BOOL
    _k32.CreateEventW.argtypes = [ctypes.c_void_p, wintypes.BOOL, wintypes.BOOL, wintypes.LPCWSTR]
    _k32.CreateEventW.restype = wintypes.HANDLE
    _k32.ResetEvent.argtypes = [wintypes.HANDLE]
    _k32.ResetEvent.restype = wintypes.BOOL
    _k32.GetOverlappedResult.argtypes = [
        wintypes.HANDLE,
        ctypes.POINTER(OVERLAPPED),
        ctypes.POINTER(wintypes.DWORD),
        wintypes.BOOL,
    ]
    _k32.GetOverlappedResult.restype = wintypes.BOOL
    _k32.CancelIoEx.argtypes = [wintypes.HANDLE, ctypes.POINTER(OVERLAPPED)]
    _k32.CancelIoEx.restype = wintypes.BOOL
    _k32.GetCommState.argtypes = [wintypes.HANDLE, ctypes.POINTER(DCB)]
    _k32.GetCommState.restype = wintypes.BOOL
    _k32.SetCommState.argtypes = [wintypes.HANDLE, ctypes.POINTER(DCB)]
    _k32.SetCommState.restype = wintypes.BOOL
    _k32.EscapeCommFunction.argtypes = [wintypes.HANDLE, wintypes.DWORD]
    _k32.EscapeCommFunction.restype = wintypes.BOOL
    _k32.SetCommTimeouts.argtypes = [wintypes.HANDLE, ctypes.POINTER(COMMTIMEOUTS)]
    _k32.SetCommTimeouts.restype = wintypes.BOOL
    _k32.SetCommMask.argtypes = [wintypes.HANDLE, wintypes.DWORD]
    _k32.SetCommMask.restype = wintypes.BOOL
    _k32.WaitCommEvent.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD), ctypes.POINTER(OVERLAPPED)]
    _k32.WaitCommEvent.restype = wintypes.BOOL
    _k32.WaitForSingleObject.argtypes = [wintypes.HANDLE, wintypes.DWORD]
    _k32.WaitForSingleObject.restype = wintypes.DWORD
    _k32.SetupComm.argtypes = [wintypes.HANDLE, wintypes.DWORD, wintypes.DWORD]
    _k32.SetupComm.restype = wintypes.BOOL
    _k32.PurgeComm.argtypes = [wintypes.HANDLE, wintypes.DWORD]
    _k32.PurgeComm.restype = wintypes.BOOL
    _k32.ClearCommError.argtypes = [
        wintypes.HANDLE,
        ctypes.POINTER(wintypes.DWORD),
        ctypes.POINTER(COMSTAT),
    ]
    _k32.ClearCommError.restype = wintypes.BOOL
    _k32.ReadFile.argtypes = [
        wintypes.HANDLE,
        ctypes.c_void_p,
        wintypes.DWORD,
        ctypes.POINTER(wintypes.DWORD),
        ctypes.POINTER(OVERLAPPED),
    ]
    _k32.ReadFile.restype = wintypes.BOOL
    _k32.WriteFile.argtypes = [
        wintypes.HANDLE,
        ctypes.c_char_p,
        wintypes.DWORD,
        ctypes.POINTER(wintypes.DWORD),
        ctypes.POINTER(OVERLAPPED),
    ]
    _k32.WriteFile.restype = wintypes.BOOL

    try:
        _winmm = ctypes.WinDLL("winmm")
        _winmm.timeBeginPeriod.argtypes = [wintypes.UINT]
        _winmm.timeBeginPeriod.restype = wintypes.UINT
        _winmm.timeEndPeriod.argtypes = [wintypes.UINT]
        _winmm.timeEndPeriod.restype = wintypes.UINT
    except OSError:
        _winmm = None
else:
    DCB = None  # type: ignore[assignment]
    COMMTIMEOUTS = None  # type: ignore[assignment]
    OVERLAPPED = None  # type: ignore[assignment]
    COMSTAT = None  # type: ignore[assignment]
    MAX_SYNC_RX_SPINS = 4
    _k32 = None
    _winmm = None


class Win32SerialPort:
    """Full-duplex overlapped serial port wrapper using Windows Kernel32 APIs."""

    def __init__(self, port: str, baudrate: int = 115200) -> None:
        self.port = port
        self.baudrate = baudrate
        self._handle: Optional[int] = None
        self._rx_event: Optional[int] = None
        self._wait_event: Optional[int] = None
        self._tx_event: Optional[int] = None
        self._rx_ov = OVERLAPPED() if os.name == "nt" else None
        self._wait_ov = OVERLAPPED() if os.name == "nt" else None
        self._rx_mask = wintypes.DWORD() if os.name == "nt" else None
        self._rx_count = wintypes.DWORD() if os.name == "nt" else None
        self._wait_count = wintypes.DWORD() if os.name == "nt" else None
        self._comm_errors = wintypes.DWORD() if os.name == "nt" else None
        self._comstat = COMSTAT() if os.name == "nt" else None
        self._waiting_rx = False
        self._closing = False
        self._tx_ov = OVERLAPPED() if os.name == "nt" else None
        self._rx_buf = bytearray()
        self._read_buf = ctypes.create_string_buffer(16384)
        self._read_lock = threading.Lock()
        self._write_lock = threading.Lock()
        self._timer_1ms = False
        self._open()

    def _configure_dcb(self, handle: int, baudrate: int) -> None:
        dcb = DCB()
        dcb.DCBlength = ctypes.sizeof(DCB)
        if not _k32.GetCommState(handle, ctypes.byref(dcb)):
            raise OSError(f"GetCommState failed (Win32 error {ctypes.get_last_error()})")
        dcb.BaudRate = baudrate
        dcb.ByteSize = 8
        dcb.Parity = 0      # NOPARITY
        dcb.StopBits = 0    # ONESTOPBIT
        dcb.fBinary = 1
        dcb.fParity = 0
        dcb.fOutxCtsFlow = 0
        dcb.fOutxDsrFlow = 0
        # A previously opened port can retain text-mode filtering in its DCB.
        dcb.fDsrSensitivity = 0
        dcb.fNull = 0
        dcb.fErrorChar = 0
        dcb.fAbortOnError = 0
        dcb.fOutX = 0
        dcb.fInX = 0
        # Keep RTS/DTR inactive so CH330N RTS# does not pulse WS63 EN reset
        dcb.fDtrControl = 0
        dcb.fRtsControl = 0
        if not _k32.SetCommState(handle, ctypes.byref(dcb)):
            raise OSError(f"SetCommState({baudrate}) failed (Win32 error {ctypes.get_last_error()})")

    def _open(self) -> None:
        if os.name != "nt":
            raise RuntimeError("Win32SerialPort is only supported on Windows.")
        device_name = self.port if self.port.startswith("\\\\.\\") else f"\\\\.\\{self.port}"
        handle = _k32.CreateFileW(
            device_name,
            GENERIC_READ | GENERIC_WRITE,
            0,
            None,
            OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED,
            None,
        )
        if handle == INVALID_HANDLE_VALUE or handle is None:
            err = ctypes.get_last_error()
            raise OSError(f"Failed to open serial port {self.port} (Win32 error {err})")

        self._handle = handle
        try:
            self._rx_event = _k32.CreateEventW(None, True, False, None)
            self._wait_event = _k32.CreateEventW(None, True, False, None)
            self._tx_event = _k32.CreateEventW(None, True, False, None)
            if not self._rx_event or not self._wait_event or not self._tx_event:
                raise OSError(f"CreateEventW failed (Win32 error {ctypes.get_last_error()})")

            _k32.SetupComm(handle, 65536, 32768)
            self._configure_dcb(handle, self.baudrate)

            # Avoid the CH341S64 first-byte timeout path. Wait on EV_RXCHAR only
            # when an immediate bulk read finds the input queue empty.
            timeouts = COMMTIMEOUTS(
                ReadIntervalTimeout=MAXDWORD,
                ReadTotalTimeoutMultiplier=0,
                ReadTotalTimeoutConstant=0,
                WriteTotalTimeoutMultiplier=0,
                WriteTotalTimeoutConstant=1000,
            )
            if not _k32.SetCommTimeouts(handle, ctypes.byref(timeouts)):
                raise OSError(f"SetCommTimeouts failed (Win32 error {ctypes.get_last_error()})")
            if not _k32.SetCommMask(handle, EV_RXCHAR):
                raise OSError(f"SetCommMask failed (Win32 error {ctypes.get_last_error()})")

            if _winmm is not None and _winmm.timeBeginPeriod(1) == 0:
                self._timer_1ms = True

            self._flush_input_locked()
        except Exception:
            self.close()
            raise

    def set_baudrate(self, baudrate: int) -> None:
        with self._write_lock, self._read_lock:
            if self._closing or self._handle is None:
                raise OSError("Serial port is closed")
            self._cancel_rx_wait()
            if baudrate != self.baudrate:
                self._configure_dcb(self._handle, baudrate)
                self.baudrate = baudrate
            self._flush_input_locked()

    def set_signals(self, dtr: bool, rts: bool) -> None:
        with self._write_lock:
            if self._handle is None:
                raise OSError("Serial port is closed")
            for signal in (SETRTS if rts else CLRRTS, SETDTR if dtr else CLRDTR):
                if not _k32.EscapeCommFunction(self._handle, signal):
                    raise ctypes.WinError(ctypes.get_last_error())

    def _flush_input_locked(self) -> None:
        self._rx_buf.clear()
        if self._handle is not None:
            self._cancel_rx_wait()
            _k32.PurgeComm(self._handle, PURGE_RXCLEAR | PURGE_RXABORT)

    def flush_input(self) -> None:
        with self._read_lock:
            self._flush_input_locked()

    def cancel_io(self) -> None:
        if self._handle is not None:
            _k32.CancelIoEx(self._handle, None)

    def write(self, data: bytes) -> None:
        from ctypes import wintypes

        with self._write_lock:
            handle = self._handle
            if handle is None or self._tx_event is None:
                raise OSError("Serial port is closed")
            written = wintypes.DWORD(0)
            offset = 0
            ov = self._tx_ov
            while offset < len(data):
                chunk = data[offset:]
                _k32.ResetEvent(self._tx_event)
                ov.Internal = 0
                ov.InternalHigh = 0
                ov.Offset = 0
                ov.OffsetHigh = 0
                ov.hEvent = self._tx_event
                ok = _k32.WriteFile(handle, chunk, len(chunk), ctypes.byref(written), ctypes.byref(ov))
                if not ok:
                    err = ctypes.get_last_error()
                    if err == ERROR_IO_PENDING:
                        ok2 = _k32.GetOverlappedResult(handle, ctypes.byref(ov), ctypes.byref(written), True)
                        if not ok2:
                            raise OSError(
                                f"WriteFile(overlapped) failed on {self.port} (Win32 error {ctypes.get_last_error()})"
                            )
                    else:
                        raise OSError(f"WriteFile failed on {self.port} (Win32 error {err})")
                if written.value == 0:
                    raise OSError(f"WriteFile wrote 0 bytes on {self.port}")
                offset += written.value

    def _reset_rx(self) -> None:
        if not _k32.ResetEvent(self._rx_event):
            raise ctypes.WinError(ctypes.get_last_error())
        ov = self._rx_ov
        ov.Internal = ov.InternalHigh = ov.Offset = ov.OffsetHigh = 0
        ov.hEvent = self._rx_event

    def _reset_wait(self) -> None:
        if not _k32.ResetEvent(self._wait_event):
            raise ctypes.WinError(ctypes.get_last_error())
        ov = self._wait_ov
        ov.Internal = ov.InternalHigh = ov.Offset = ov.OffsetHigh = 0
        ov.hEvent = self._wait_event

    def _cancel_rx_wait(self) -> None:
        # Called with the read lock. CancelIoEx alone doesn't release OVERLAPPED.
        if self._waiting_rx:
            ov = ctypes.byref(self._wait_ov)
            _k32.CancelIoEx(self._handle, ov)
            _k32.GetOverlappedResult(self._handle, ov, ctypes.byref(self._wait_count), True)
            self._waiting_rx = False

    def _read_now(self, handle: int, n: int) -> bytes:
        ov = ctypes.byref(self._rx_ov)
        count = ctypes.byref(self._rx_count)
        self._reset_rx()
        self._rx_count.value = 0
        if not _k32.ReadFile(handle, self._read_buf, n, count, ov):
            err = ctypes.get_last_error()
            if err == ERROR_IO_PENDING:
                if _k32.GetOverlappedResult(handle, ov, count, True):
                    err = 0
                else:
                    err = ctypes.get_last_error()
            if err == ERROR_OPERATION_ABORTED:
                return b""
            if err:
                raise OSError(f"ReadFile failed on {self.port} (Win32 error {err})")
        if self._rx_count.value:
            return self._read_buf[: self._rx_count.value]
        return b""

    def read_some(self, max_bytes: int = 4096) -> bytes:
        with self._read_lock:
            handle = self._handle
            if handle is None or self._rx_event is None or self._wait_event is None or max_bytes <= 0:
                return b""
            n = min(max_bytes, len(self._read_buf))
            wait_ov = ctypes.byref(self._wait_ov)
            wait_count = ctypes.byref(self._wait_count)
            deadline = None
            sync_spins = 0
            while not self._closing:
                if self._waiting_rx:
                    # An idle tick is for the parser. Keep the same native wait
                    # alive across ticks and never reset its event while pending.
                    if deadline is None:
                        deadline = time.monotonic() + RX_IDLE_MS / 1000
                    remaining = max(1, round((deadline - time.monotonic()) * 1000))
                    status = _k32.WaitForSingleObject(self._wait_event, remaining)
                    if status == WAIT_TIMEOUT:
                        # Defensive check: if a buggy driver missed an EV_RXCHAR edge,
                        # drain queued bytes via the dedicated read OVERLAPPED without
                        # disturbing the still-pending WaitCommEvent OVERLAPPED.
                        self._comstat.cbInQue = 0
                        if _k32.ClearCommError(handle, ctypes.byref(self._comm_errors), ctypes.byref(self._comstat)):
                            if self._comstat.cbInQue > 0:
                                rescued = self._read_now(handle, n)
                                if rescued:
                                    return rescued
                        return b""
                    if status != 0:
                        raise ctypes.WinError(ctypes.get_last_error())
                    ok = _k32.GetOverlappedResult(handle, wait_ov, wait_count, True)
                    self._waiting_rx = False
                    if not ok:
                        err = ctypes.get_last_error()
                        if err == ERROR_OPERATION_ABORTED:
                            return b""
                        raise OSError(f"WaitCommEvent failed on {self.port} (Win32 error {err})")
                    if self._closing or not self._rx_mask.value & EV_RXCHAR:
                        return b""

                chunk = self._read_now(handle, n)
                if chunk:
                    return chunk

                # The mask stays armed between calls. An event for data already
                # drained can complete immediately; retry up to MAX_SYNC_RX_SPINS.
                if sync_spins >= MAX_SYNC_RX_SPINS:
                    return b""
                now = time.monotonic()
                if deadline is None:
                    deadline = now + RX_IDLE_MS / 1000
                if self._closing or now >= deadline:
                    return b""
                self._reset_wait()
                self._rx_mask.value = 0
                if _k32.WaitCommEvent(handle, ctypes.byref(self._rx_mask), wait_ov):
                    if not self._rx_mask.value & EV_RXCHAR:
                        return b""
                    sync_spins += 1
                else:
                    err = ctypes.get_last_error()
                    if err == ERROR_OPERATION_ABORTED:
                        return b""
                    if err != ERROR_IO_PENDING:
                        raise OSError(f"WaitCommEvent failed on {self.port} (Win32 error {err})")
                    self._waiting_rx = True
            return b""

    def readline(self, timeout_s: float) -> Optional[str]:
        if self._handle is None:
            raise OSError("Serial port is closed")
        deadline = time.monotonic() + timeout_s
        while True:
            nl = self._rx_buf.find(b"\n")
            if nl != -1:
                line = bytes(self._rx_buf[: nl + 1])
                del self._rx_buf[: nl + 1]
                return line.decode("ascii", errors="ignore").strip()
            if time.monotonic() >= deadline:
                return None
            chunk = self.read_some(1024)
            if chunk:
                self._rx_buf.extend(chunk)

    def close(self) -> None:
        self._closing = True
        if self._handle is not None:
            _k32.CancelIoEx(self._handle, None)
        with self._write_lock, self._read_lock:
            self._cancel_rx_wait()
            if self._timer_1ms and _winmm is not None:
                try:
                    _winmm.timeEndPeriod(1)
                except OSError:
                    pass
                self._timer_1ms = False
            if self._handle is not None:
                _k32.CloseHandle(self._handle)
                self._handle = None
            if self._rx_event is not None:
                _k32.CloseHandle(self._rx_event)
                self._rx_event = None
            if self._wait_event is not None:
                _k32.CloseHandle(self._wait_event)
                self._wait_event = None
            if self._tx_event is not None:
                _k32.CloseHandle(self._tx_event)
                self._tx_event = None
