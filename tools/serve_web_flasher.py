# SPDX-License-Identifier: GPL-3.0-or-later

"""Serve the Near-DAP flasher and a same-origin Windows serial connection."""

import argparse
import json
import os
import re
import secrets
import socket
import sys
import threading
import time
from dataclasses import dataclass, field
from http import HTTPStatus
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import urlsplit

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "host"))
from near_dap.serial_win32 import Win32SerialPort  # noqa: E402

BAUD_RATES = {115200, 230400, 460800, 921600, 1500000, 2000000}
MAX_PAYLOAD = 16384
IDLE_SECONDS = 20


def available_ports():
    import winreg

    try:
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"HARDWARE\DEVICEMAP\SERIALCOMM") as key:
            count = winreg.QueryInfoKey(key)[1]
            ports = {winreg.EnumValue(key, index)[1] for index in range(count)}
    except FileNotFoundError:
        return []
    return sorted((port for port in ports if re.fullmatch(r"COM[1-9][0-9]*", port)), key=lambda port: int(port[3:]))


@dataclass
class SerialSession:
    port: Win32SerialPort
    key: str = field(default_factory=secrets.token_urlsafe)
    touched: float = field(default_factory=time.monotonic)


class FlasherServer(ThreadingHTTPServer):
    def __init__(self, http_port, ports):
        self.ports = ports
        self.key = secrets.token_urlsafe()
        self.lock = threading.Lock()
        self.session = None
        super().__init__(("127.0.0.1", http_port), FlasherHandler)
        self.host = f"127.0.0.1:{self.server_port}"
        self.origin = f"http://{self.host}"

    def service_actions(self):
        with self.lock:
            if self.session and time.monotonic() - self.session.touched > IDLE_SECONDS:
                self.close_serial()

    def close_serial(self):
        if self.session:
            self.session.port.close()
            self.session = None


class FlasherHandler(SimpleHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    extensions_map = {
        **SimpleHTTPRequestHandler.extensions_map,
        ".mjs": "text/javascript",
        ".webp": "image/webp",
        ".mesh": "application/octet-stream",
    }

    def __init__(self, *args, **kwargs):
        super().__init__(*args, directory=str(ROOT / "web"), **kwargs)

    def setup(self):
        self.request.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.request.settimeout(5)
        super().setup()

    def end_headers(self):
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Content-Type-Options", "nosniff")
        super().end_headers()

    def log_request(self, code="-", size="-"):
        if not self.path.startswith("/serial/"):
            super().log_request(code, size)

    def respond(self, status, contents=b"", content_type="application/octet-stream"):
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(contents)))
        self.end_headers()
        if contents:
            self.wfile.write(contents)

    def respond_json(self, value, status=HTTPStatus.OK):
        self.respond(status, json.dumps(value).encode(), "application/json")

    def reject(self, status, message):
        self.close_connection = True
        self.respond_json({"error": message}, status)

    def do_GET(self):
        origin = self.headers.get("Origin")
        if self.headers.get("Host") != self.server.host or origin not in (None, self.server.origin):
            self.reject(HTTPStatus.FORBIDDEN, "Invalid flasher origin.")
        elif urlsplit(self.path).path == "/serial/config":
            self.respond_json({"ports": self.server.ports, "key": self.server.key})
        else:
            super().do_GET()

    def do_POST(self):
        server = self.server
        key = self.headers.get("X-Near-DAP-Key", "").encode()
        if (self.headers.get("Host") != server.host or self.headers.get("Origin") != server.origin
                or not secrets.compare_digest(key, server.key.encode())):
            self.reject(HTTPStatus.FORBIDDEN, "Invalid flasher origin or key.")
            return
        path = urlsplit(self.path).path
        if not path.startswith("/serial/"):
            self.reject(HTTPStatus.NOT_FOUND, "Unknown serial operation.")
            return
        action = path[len("/serial/"):]
        try:
            size = int(self.headers.get("Content-Length", "0"))
            if not 0 <= size <= MAX_PAYLOAD or self.headers.get("Transfer-Encoding"):
                raise ValueError("Invalid request length.")
            data = self.rfile.read(size)
            if len(data) != size:
                raise ValueError("Incomplete serial request.")
            self.serial_request(action, data)
        except (BrokenPipeError, ConnectionResetError, TimeoutError):
            self.close_connection = True
        except ValueError as error:
            self.reject(HTTPStatus.BAD_REQUEST, str(error))
        except OSError as error:
            self.reject(HTTPStatus.CONFLICT, str(error))

    def serial_request(self, action, data):
        server = self.server
        with server.lock:
            if action == "open":
                request = self.serial_options(data)
                name = request.get("port")
                if name not in server.ports:
                    raise ValueError("Invalid serial port.")
                if server.session:
                    raise OSError("Serial port is already in use in another flasher session.")
                server.session = SerialSession(Win32SerialPort(name, self.baud_rate(request)))
                self.respond_json({"session": server.session.key})
                return
            session = server.session
            if not session or self.headers.get("X-Near-DAP-Session") != session.key:
                raise OSError("Serial session is closed.")
            session.touched = time.monotonic()
            if action == "close":
                server.close_serial()
                self.respond(HTTPStatus.NO_CONTENT)
                return
        port = session.port
        if action == "read":
            self.respond(HTTPStatus.OK, port.read_some(MAX_PAYLOAD))
            return
        if action == "write":
            port.write(data)
        elif action == "baud":
            port.set_baudrate(self.baud_rate(self.serial_options(data)))
        elif action == "signals":
            request = self.serial_options(data)
            dtr, rts = request.get("dtr"), request.get("rts")
            if type(dtr) is not bool or type(rts) is not bool:
                raise ValueError("Invalid serial signals.")
            port.set_signals(dtr, rts)
        else:
            self.reject(HTTPStatus.NOT_FOUND, "Unknown serial operation.")
            return
        self.respond(HTTPStatus.NO_CONTENT)

    @staticmethod
    def serial_options(data):
        value = json.loads(data)
        if not isinstance(value, dict):
            raise ValueError("Expected serial options.")
        return value

    @staticmethod
    def baud_rate(options):
        value = options.get("baudRate")
        if type(value) is not int or value not in BAUD_RATES:
            raise ValueError("Unsupported baud rate.")
        return value


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, default=8000, help="Local HTTP port (default: 8000)")
    parser.add_argument("--serial-port", type=str.upper, help="Limit the flasher to a COM port, e.g. COM17")
    args = parser.parse_args()
    if os.name != "nt":
        parser.error("The native serial flasher requires Windows.")
    ports = available_ports()
    if args.serial_port:
        if args.serial_port not in ports:
            parser.error(f"{args.serial_port} is unavailable.")
        ports = [args.serial_port]
    if not ports:
        parser.error("No COM ports found. Connect the board first.")
    with FlasherServer(args.port, ports) as server:
        print(f"Near-DAP flasher: {server.origin}/ ({', '.join(ports)})", flush=True)
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass
        finally:
            with server.lock:
                server.close_serial()


if __name__ == "__main__":
    main()
