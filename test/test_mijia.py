"""Exercise the USB pairing flow against a simulated Xiaomi account."""
import base64
import contextlib
import hashlib
import io
import json
import sys
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

import requests
from Crypto.Cipher import ARC4
from PIL import Image, ImageDraw

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import mijia

SECURITY = base64.b64encode(b"test-only-key-material").decode()
DEVICE = {"did": "4026531841", "model": "cuco.plug.v3", "name": "插座" * 20,
          "localip": "192.168.1.20", "token": "0123456789abcdef" * 2}
QR = "https://sgp.account.xiaomi.com/longPolling/qr?test=pair"
POLL = "https://sgp.lp.account.xiaomi.com/longPolling/auth"
STS = "https://sts.api.io.mi.com/sts"


def response(content=b"", token=None):
    result = requests.Response()
    result.status_code = 200
    result._content = content
    if token:
        result.cookies.set("serviceToken", token)
    return result


class PairingTest(unittest.TestCase):
    def setUp(self):
        self.http = Mock()

    def test_cloud_to_usb(self):
        polls = 0
        image = Image.new("L", (116, 116), 255)
        mark = ImageDraw.Draw(image)
        for x, y in ((16, 16), (72, 16), (16, 72)):
            mark.rectangle((x, y, x + 27, y + 27), fill=0)
        png = io.BytesIO()
        image.save(png, format="PNG")

        def account(url, **kwargs):
            nonlocal polls
            self.assertFalse(kwargs["allow_redirects"])
            if url == mijia.ACCOUNT + "/longPolling/loginUrl":
                data = {"qr": QR, "lp": POLL, "timeout": 300}
            elif url == QR:
                return response(png.getvalue())
            elif url == POLL:
                polls += 1
                if polls <= 2:
                    pending = response()
                    pending.status_code = 403 if polls == 1 else 502
                    return pending
                data = {"userId": "15", "ssecurity": SECURITY, "location": STS}
            else:
                self.assertEqual(url, STS)
                return response(token="test-service-token")
            return response(b"&&&START&&&" + json.dumps(data).encode())

        def api(url, *, params, cookies, **kwargs):
            path = url.removeprefix("https://api.io.mi.com/app")
            nonce = base64.b64decode(params["_nonce"])
            key = hashlib.sha256(base64.b64decode(SECURITY) + nonce).digest()
            signature = hashlib.sha1("&".join(("POST", path, "data=" + params["data"],
                "rc4_hash__=" + params["rc4_hash__"], base64.b64encode(key).decode())).encode()).digest()
            self.assertEqual(base64.b64decode(params["signature"]), signature)
            self.assertEqual(cookies["serviceToken"], "test-service-token")

            def crypt(value):
                return ARC4.new(key, drop=1024).encrypt(value)

            body = json.loads(crypt(base64.b64decode(params["data"])))
            if path == "/v2/homeroom/gethome":
                data = {"homelist": [{"id": 16}]}
            elif path == "/v2/user/get_device_cnt":
                data = {"share": {"share_family": [{"home_id": 16, "home_owner": 15}]}}
            else:
                self.assertEqual(path, "/v2/home/home_device_list")
                self.assertEqual((body["home_owner"], body["home_id"]), (15, 16))
                offline = dict(DEVICE, did="101", localip="")
                bluetooth = dict(DEVICE, did="blt.1")
                data = {"device_info": [offline, bluetooth, DEVICE, DEVICE]}
            return response(base64.b64encode(crypt(json.dumps({"code": 0, "result": data}).encode())))

        self.http.get.side_effect = account
        self.http.post.side_effect = api
        calls = []

        def usb(body):
            calls.append(body)
            if body["op"] == "start":
                return {"run": 77}
            self.assertEqual(body["run"], 77)
            if body["op"] == "ready":
                return {"synced": 1}
            return {"reachable": body.get("id") == int(DEVICE["did"]), "full": False}

        log = io.StringIO()
        with contextlib.redirect_stdout(log), patch.object(mijia.time, "sleep"):
            mijia.pair(usb, self.http, "cn")
        self.assertEqual(polls, 3)
        self.assertEqual([c["op"] for c in calls], ["start", "qr", "qr_chunk", "verify", "probe", "probe", "ready"])
        self.assertEqual(calls[1]["size"], 21)
        self.assertTrue(calls[2]["hex"].startswith("fe03ff"))
        self.assertEqual(calls[4]["id"], 101)
        self.assertEqual(calls[5]["id"], 4026531841)
        self.assertLessEqual(len(calls[5]["name"].encode()), 47)
        self.assertIn("1 台", log.getvalue())
        for secret in (QR, SECURITY, DEVICE["token"], "test-service-token"):
            self.assertNotIn(secret, log.getvalue())

    def test_failed_qr_clears_session(self):
        self.http.get.return_value = response(b'{"lp":"https://account.xiaomi.com.example.org/"}')
        send = Mock(return_value={"run": 55})
        with self.assertRaises(mijia.PairingError):
            mijia.pair(send, self.http, "cn")
        send.assert_called_with({"op": "failed", "run": 55})


if __name__ == "__main__":
    unittest.main()
