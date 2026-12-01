import sys
import time
import unittest
from pathlib import Path
from threading import Event, Thread
from unittest.mock import patch

import requests

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import mijia_service as service


class ServiceTest(unittest.TestCase):
    def setUp(self):
        self.server = service.Server(("127.0.0.1", 0), service.Handler)
        self.server.authorization = b"Bearer test-key"
        self.server.device_keys = {"enrolled": b"Bearer board-key", "other": b"Bearer other-key"}
        self.server.pairings = service.Pairings()
        self.worker = Thread(target=self.server.serve_forever, kwargs={"poll_interval": .01}, daemon=True)
        self.worker.start()
        self.base = f"http://127.0.0.1:{self.server.server_port}"
        self.client = requests.Session()
        self.client.trust_env = False
        self.client.headers["Authorization"] = "Bearer test-key"
        self.approval = Event()

    def tearDown(self):
        self.approval.set()
        self.client.close()
        self.server.shutdown()
        self.worker.join()
        self.server.server_close()

    def post(self, op, *, device="device_a", status=200, **args):
        response = self.client.post(self.base + "/v1/pairing", json=dict(op=op, device=device, **args), timeout=2)
        self.assertEqual(response.status_code, status, response.text)
        self.assertEqual(response.headers["Cache-Control"], "no-store")
        return response.json()

    def phase(self, session, target):
        until = time.monotonic() + 2
        while time.monotonic() < until:
            value = self.post("poll", session=session)
            if value["phase"] == target:
                return value
            time.sleep(.01)
        self.fail(f"did not reach {target}")

    def test_approval_is_scoped_and_delivered_only_to_initiator(self):
        def approve(*args, cancelled):
            self.approval.wait(2)
            self.assertFalse(cancelled())
            return ("private-account", "private-security", "private-cookie")

        plug = {"did": "164", "name": "插座", "model": "cuco.plug.v3",
                "localip": "192.168.1.20", "token": "0123456789abcdef" * 2}
        with patch.object(service, "make_qr", return_value=((21, b"\x00" * 56), "private-poll", 60)), \
             patch.object(service, "confirm_qr", side_effect=approve), patch.object(service, "XiaomiHome") as home:
            home.return_value.devices.return_value = [plug, plug]
            session = self.post("start", region="cn")["session"]
            result = self.phase(session, "scan")
            self.assertEqual(result["qr"]["size"], 21)
            self.assertEqual(self.post("start", region="cn")["session"], session)
            self.post("poll", device="device_b", session=session, status=404)
            self.approval.set()
            result = self.phase(session, "ready")
            self.assertEqual(result["devices"], [service.candidate(plug)])
            self.assertNotIn("private-", str(result))
            self.post("poll", device="device_b", session=session, status=404)
            self.post("close", session=session)
            self.post("poll", session=session, status=404)

    def test_gateway_auth_is_required(self):
        self.client.headers["Authorization"] = "Bearer incorrect"
        self.post("start", region="cn", status=401)
        self.assertEqual(self.client.get(self.base + "/healthz", timeout=2).json(), {"ok": True})

    def test_device_token_scopes_sessions_and_paginates_inventory(self):
        template = {"name": "Plug", "model": "cuco.plug.v3", "localip": "192.168.1.20",
                    "token": "0123456789abcdef" * 2}
        with patch.object(service, "make_qr", return_value=((21, b"\x00" * 56), "private-poll", 60)), \
             patch.object(service, "confirm_qr", return_value=("owner", "key", "cookie")), \
             patch.object(service, "XiaomiHome") as home:
            home.return_value.devices.return_value = [dict(template, did=i) for i in range(1, 10)]
            self.client.headers["Authorization"] = "Bearer board-key"
            session = self.post("start", device="untrusted", region="cn", attempt=5)["session"]
            first = self.phase(session, "ready")
            self.assertEqual((len(first["devices"]), first["next"]), (8, 8))
            last = self.post("poll", session=session, offset=8)
            self.assertEqual([d["id"] for d in last["devices"]], [9])
            self.assertNotIn("next", last)
            self.client.headers["Authorization"] = "Bearer other-key"
            self.post("poll", device="enrolled", session=session, status=404)
            self.client.headers["Authorization"] = "Bearer board-key"
            newer = self.post("start", region="cn", attempt=6)["session"]
            self.assertNotEqual(newer, session)
            self.post("poll", session=session, status=404)
            self.phase(newer, "ready")


if __name__ == "__main__":
    unittest.main()
