# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

"""Win32 receive tests. No native handles, ports, timers or hardware."""

import ctypes
import os
import pathlib
import sys
import threading
import unittest
from unittest.mock import Mock, patch

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / "host"))
from near_dap import serial_win32 as serial  # noqa: E402


@unittest.skipUnless(os.name == "nt", "uses the actual Windows ctypes layout")
class TestWin32Rx(unittest.TestCase):
    def setUp(self):
        api = self.api = Mock()
        api.CreateFileW.return_value = 11
        api.CreateEventW.side_effect = [12, 13]
        self.pending = None
        self.cancelled = False
        self.queue = bytearray()
        self.stale = False
        api.ReadFile.side_effect = self.read
        api.WaitCommEvent.side_effect = self.arm
        api.WaitForSingleObject.side_effect = self.wait
        api.GetOverlappedResult.side_effect = self.reap
        api.ResetEvent.side_effect = self.check_idle
        api.SetCommState.side_effect = self.check_idle
        api.CloseHandle.side_effect = self.check_idle
        api.CancelIoEx.side_effect = self.cancel
        kernel = patch.multiple(serial, _k32=api, _winmm=None)
        kernel.start()
        self.addCleanup(kernel.stop)
        self.port = serial.Win32SerialPort("MOCK", 2000000)
        self.addCleanup(self.port.close)

    def check_idle(self, *_):
        self.assertIsNone(self.pending, "OVERLAPPED still in use")
        return True

    def read(self, handle, buf, size, count, ov):
        self.check_idle()
        n = min(len(self.queue), size)
        buf[:n] = self.queue[:n]
        del self.queue[:n]
        count._obj.value = n
        return True

    def arm(self, handle, mask, ov):
        self.check_idle()
        if self.stale:
            self.stale = False
            mask._obj.value = 1
            return True
        self.pending = (mask._obj, ov._obj)
        ctypes.set_last_error(997)
        return False

    def wait(self, event, ms):
        self.assertEqual(event, 12)
        self.assertTrue(0 < ms <= 20)
        if not self.queue:
            return 258
        self.pending[0].value = 1
        return 0

    def cancel(self, handle, ov):
        self.cancelled = True
        return True

    def reap(self, handle, ov, count, blocking):
        self.assertIs(ov._obj, self.pending[1])
        self.pending = None
        if self.cancelled:
            self.cancelled = False
            ctypes.set_last_error(995)
            return False
        return True

    def test_mask_idle_and_bulk(self):
        t = self.api.SetCommTimeouts.call_args.args[1]._obj
        self.assertEqual([getattr(t, name) for name, _ in t._fields_], [0xffffffff, 0, 0, 0, 1000])
        self.api.SetCommMask.assert_called_once_with(11, 1)
        self.stale = True
        for _ in range(3):
            self.assertEqual(self.port.read_some(), b"")
        self.assertEqual(self.api.WaitCommEvent.call_count, 2)
        self.assertEqual(self.api.ReadFile.call_count, 2)
        self.api.CancelIoEx.assert_not_called()
        payload = bytes(range(256)) * 4096 + b"tail"
        self.queue.extend(payload)
        frames = [self.port.read_some(32768) for _ in range(65)]
        self.assertEqual(b"".join(frames), payload)
        self.assertEqual(self.api.ReadFile.call_count, 67)
        self.assertEqual(self.api.WaitCommEvent.call_count, 2)
        self.assertEqual(self.api.WaitForSingleObject.call_count, 4)

    def test_close_and_baud_change_reap_idle_wait(self):
        self.port.read_some()
        self.port.set_baudrate(115200)
        self.assertIsNone(self.pending)
        self.port.read_some()
        self.port.close()
        self.port.close()
        self.assertEqual(self.api.GetOverlappedResult.call_count, 2)
        self.assertEqual(self.api.CloseHandle.call_count, 3)

    def test_close_during_active_wait(self):
        armed, released = threading.Event(), threading.Event()

        def wait(*_):
            armed.set()
            self.assertTrue(released.wait(2))
            return 0

        def cancel(*args):
            self.cancel(*args)
            released.set()
            return True

        self.api.WaitForSingleObject.side_effect = wait
        self.api.CancelIoEx.side_effect = cancel
        result = []
        thread = threading.Thread(target=lambda: result.append(self.port.read_some()))
        thread.start()
        self.assertTrue(armed.wait(2))
        self.port.close()
        thread.join(2)
        self.assertEqual(result, [b""])
        self.assertIsNone(self.pending)
        self.assertEqual(self.api.CloseHandle.call_count, 3)

    def test_pending_read_and_error(self):
        def pending(*_):
            ctypes.set_last_error(997)
            return False

        def fail_wait(*_):
            ctypes.set_last_error(5)
            return False

        def finish(handle, ov, count, blocking):
            self.assertTrue(blocking)
            self.port._read_buf[:3] = b"abc"
            count._obj.value = 3
            return True

        self.api.ReadFile.side_effect = pending
        self.api.GetOverlappedResult.side_effect = finish
        self.assertEqual(self.port.read_some(), b"abc")
        self.api.ReadFile.side_effect = self.read
        self.api.WaitCommEvent.side_effect = fail_wait
        with self.assertRaisesRegex(OSError, "WaitCommEvent.*5"):
            self.port.read_some()

    def test_failed_mask_closes_handles(self):
        self.port.close()
        self.api.CreateEventW.side_effect = [14, 15]
        self.api.SetCommMask.return_value = False
        with self.assertRaisesRegex(OSError, "SetCommMask"):
            serial.Win32SerialPort("MOCK")
        self.assertEqual(self.api.CloseHandle.call_count, 6)


if __name__ == "__main__":
    unittest.main()
