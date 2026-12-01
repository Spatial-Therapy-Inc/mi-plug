"""Xiaomi authorization service for enrolled round screens."""

from __future__ import annotations

from dataclasses import dataclass, field
from hmac import compare_digest
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from ipaddress import IPv4Address
import json
import logging
import os
from pathlib import Path
import re
import secrets
from threading import Event, Lock, Thread
import time

import requests

from mijia import REGIONS, XiaomiHome, candidate, confirm_qr, make_qr

LOG = logging.getLogger("tikpal-mijia")
MAX_PENDING = 16
BODY_MAX = 1024
RESULT_TTL = 60
PAGE_SIZE = 8


@dataclass
class Pairing:
    id: str = field(default_factory=lambda: secrets.token_urlsafe(24))
    deadline: float = field(default_factory=lambda: time.monotonic() + 30)
    stopped: Event = field(default_factory=Event)
    phase: str = "starting"
    attempt: int | None = None
    qr: dict | None = None
    devices: list = field(default_factory=list)


class Pairings:
    def __init__(self):
        self.lock = Lock()
        self.sessions = {}
        self.slots = 0

    def reap(self):
        now = time.monotonic()
        with self.lock:
            for device, state in list(self.sessions.items()):
                if state.deadline <= now:
                    state.stopped.set()
                    del self.sessions[device]

    def start(self, device, region, attempt=None):
        self.reap()
        with self.lock:
            current = self.sessions.get(device)
            if current and current.phase != "failed" and current.attempt == attempt:
                return HTTPStatus.OK, self.describe(current)
            if self.slots >= MAX_PENDING or (not current and len(self.sessions) >= MAX_PENDING):
                return HTTPStatus.SERVICE_UNAVAILABLE, {"error": "BUSY"}
            if current:
                current.stopped.set()
            state = Pairing(attempt=attempt)
            self.sessions[device] = state
            self.slots += 1
        Thread(target=self.run, args=(state, region), daemon=True).start()
        return HTTPStatus.OK, {"session": state.id, "phase": "starting"}

    def report(self, device, session, cancel=False, offset=None):
        self.reap()
        with self.lock:
            state = self.sessions.get(device)
            if not state or state.id != session:
                return HTTPStatus.NOT_FOUND, {"error": "SESSION_GONE"}
            if cancel:
                state.stopped.set()
                del self.sessions[device]
                return HTTPStatus.OK, {"phase": "closed"}
            result = self.describe(state)
            if offset is not None and state.phase == "ready":
                devices = state.devices
                result["devices"] = devices[offset:offset + PAGE_SIZE]
                if offset + PAGE_SIZE < len(devices):
                    result["next"] = offset + PAGE_SIZE
            return HTTPStatus.OK, result

    @staticmethod
    def describe(state):
        result = {"session": state.id, "phase": state.phase}
        if state.phase == "scan":
            result["qr"] = state.qr
            result["seconds"] = max(1, int(state.deadline - time.monotonic()))
        if state.phase == "ready":
            result["devices"] = state.devices
        return result

    def run(self, state, region):
        stage = "qr"
        try:
            with requests.Session() as provider:
                (size, bitmap), poll, seconds = make_qr(provider)
                with self.lock:
                    if state.stopped.is_set():
                        return
                    deadline = time.monotonic() + seconds
                    state.deadline = deadline
                    state.qr = {"size": size, "hex": bitmap.hex()}
                    state.phase = "scan"
                LOG.info("qr prepared")
                stage = "authorization"
                auth = confirm_qr(provider, poll, deadline, cancelled=state.stopped.is_set)
                with self.lock:
                    if state.stopped.is_set():
                        return
                    state.qr = None
                    state.phase = "authorized"
                    state.deadline = time.monotonic() + 90
                LOG.info("authorization received")
                stage = "inventory"
                found = {}
                for raw in XiaomiHome(provider, region, auth).devices():
                    if state.stopped.is_set():
                        return
                    device = candidate(raw)
                    if device is not None:
                        found[device["id"]] = device
                with self.lock:
                    if state.stopped.is_set():
                        return
                    state.devices = list(found.values())
                    state.phase = "ready"
                    state.deadline = time.monotonic() + RESULT_TTL
                LOG.info("inventory ready: %d candidates", len(found))
        except Exception as error:
            if not state.stopped.is_set():
                LOG.warning("%s failed: %s", stage, type(error).__name__)
                with self.lock:
                    state.qr = None
                    state.phase = "failed"
                    state.deadline = time.monotonic() + RESULT_TTL
        finally:
            with self.lock:
                self.slots -= 1


class Server(ThreadingHTTPServer):
    def service_actions(self):
        self.pairings.reap()


class Handler(BaseHTTPRequestHandler):
    def setup(self):
        self.request.settimeout(5)
        super().setup()

    def log_message(self, format, *args):
        pass

    def reply(self, status, body):
        data = json.dumps(body, separators=(",", ":")).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        if self.path == "/healthz":
            self.reply(HTTPStatus.OK, {"ok": True})
        else:
            self.reply(HTTPStatus.NOT_FOUND, {"error": "NOT_FOUND"})

    def do_POST(self):
        auth = self.headers.get("Authorization", "").encode()
        gateway = compare_digest(auth, self.server.authorization)
        enrolled = next((device for device, key in self.server.device_keys.items()
                         if compare_digest(auth, key)), None)
        if not gateway and enrolled is None:
            self.reply(HTTPStatus.UNAUTHORIZED, {"error": "UNAUTHORIZED"})
            return
        if self.path != "/v1/pairing":
            self.reply(HTTPStatus.NOT_FOUND, {"error": "NOT_FOUND"})
            return
        try:
            size = int(self.headers.get("Content-Length", "0"))
            data = json.loads(self.rfile.read(size)) if 0 < size <= BODY_MAX else None
        except (ValueError, OSError):
            data = None
        device = (enrolled or data.get("device")) if isinstance(data, dict) else None
        if not isinstance(device, str) or not re.fullmatch(r"[A-Za-z0-9_-]{1,128}", device):
            self.reply(HTTPStatus.BAD_REQUEST, {"error": "BAD_REQUEST"})
            return
        op = data.get("op")
        if op == "start" and data.get("region") in REGIONS:
            attempt = data.get("attempt")
            if enrolled is not None and (type(attempt) is not int or not 1 <= attempt <= 0xffffffff):
                result = HTTPStatus.BAD_REQUEST, {"error": "BAD_REQUEST"}
            else:
                result = self.server.pairings.start(device, data["region"], attempt)
        elif op in ("poll", "close") and isinstance(data.get("session"), str):
            offset = data.get("offset", 0) if enrolled is not None else None
            if enrolled is not None and (type(offset) is not int or not 0 <= offset <= 100000):
                result = HTTPStatus.BAD_REQUEST, {"error": "BAD_REQUEST"}
            else:
                result = self.server.pairings.report(device, data["session"], cancel=op == "close", offset=offset)
        else:
            result = HTTPStatus.BAD_REQUEST, {"error": "BAD_REQUEST"}
        self.reply(*result)


def main():
    logging.basicConfig(level=logging.INFO, format="%(message)s")
    listen_host = IPv4Address(os.environ["MIJIA_LISTEN_HOST"])
    if not listen_host.is_loopback:
        raise ValueError("the authorization service must listen on IPv4 loopback")
    credentials = Path(os.environ["CREDENTIALS_DIRECTORY"])
    key = (credentials / "gateway-key").read_bytes().strip()
    keys = json.loads((credentials / "device-keys").read_bytes())
    if len(key) < 32:
        raise ValueError("gateway key is too short")
    with Server((str(listen_host), 8787), Handler) as server:
        server.authorization = b"Bearer " + key
        server.device_keys = {device: ("Bearer " + token).encode() for device, token in keys.items()}
        server.pairings = Pairings()
        server.serve_forever()


if __name__ == "__main__":
    main()
