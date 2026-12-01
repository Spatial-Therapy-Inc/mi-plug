#!/usr/bin/env python3
"""Pair Xiaomi Home devices with Home Switch via the round screen's USB console."""
# Xiaomi QR sign-in and cloud protocol adapted from Piotr Machowski's
# Xiaomi-cloud-tokens-extractor (MIT, see LICENSE.xiaomi-cloud-tokens-extractor).
import argparse
import base64
import hashlib
from io import BytesIO
import ipaddress
import json
import os
import random
import re
import string
import time
from urllib.parse import urljoin, urlsplit

import requests
from Crypto.Cipher import ARC4
from PIL import Image

REGIONS = ("cn", "de", "us", "ru", "tw", "sg", "in", "i2")
ACCOUNT = "https://account.xiaomi.com"
SWITCH_TYPES = {"plug", "outlet", "powerstrip", "light", "lamp", "bulb", "ceiling", "fan", "switch",
                "heater", "airpurifier", "humidifier", "kettle"}


class PairingError(Exception):
    pass


def xiaomi_url(url, domain):
    parsed = urlsplit(url)
    host = parsed.hostname or ""
    if (parsed.scheme != "https" or parsed.netloc != host or
            (host != domain and not host.endswith("." + domain))):
        raise PairingError("小米返回了无效的授权地址。")
    return url


def get(session, url, domain, **kwargs):
    # Bound redirects to the same Xiaomi service before sending any session data.
    for _ in range(4):
        response = session.get(xiaomi_url(url, domain), allow_redirects=False, **kwargs)
        if not response.is_redirect:
            return response
        url = urljoin(response.url, response.headers["Location"])
        kwargs.pop("params", None)
    raise PairingError("小米授权跳转次数过多。")


def account_json(response):
    response.raise_for_status()
    return json.loads(response.text.removeprefix("&&&START&&&"))


def qr_bitmap(content):
    """Sample the original QR at module centers and pack its bits, row by row."""
    with Image.open(BytesIO(content)) as source:
        if source.width != source.height or not 21 <= source.width <= 1024:
            raise PairingError("小米返回的二维码尺寸不正确。")
        pixels = source.convert("L").point(lambda value: 255 if value < 128 else 0)
    bounds = pixels.getbbox()
    if not bounds:
        raise PairingError("小米返回了空白二维码。")
    x0, y0, x1, y1 = bounds
    grid = pixels.load()
    finder = next((x - x0 for x in range(x0, x1) if not grid[x, y0]), 0)
    if finder < 7 or finder % 7:
        raise PairingError("无法读取小米原始二维码。")
    scale = finder // 7
    size, remainder = divmod(x1 - x0, scale)
    if remainder or y1 - y0 != x1 - x0 or not 21 <= size <= 61 or size % 4 != 1:
        raise PairingError("小米原始二维码的图案尺寸不受支持。")
    packed = bytearray((size * size + 7) // 8)
    for y in range(size):
        for x in range(size):
            if grid[x0 + x * scale + scale // 2, y0 + y * scale + scale // 2]:
                bit = y * size + x
                packed[bit // 8] |= 0x80 >> (bit % 8)
    return size, packed


def make_qr(session):
    data = account_json(get(session, ACCOUNT + "/longPolling/loginUrl", "account.xiaomi.com", timeout=10, params={
        "_qrsize": "480", "qs": "%3Fsid%3Dxiaomiio%26_json%3Dtrue", "callback": "https://sts.api.io.mi.com/sts",
        "_hasLogo": "false", "sid": "xiaomiio", "serviceParam": "", "_locale": "en_GB",
        "_dc": str(int(time.time() * 1000)),
    }))
    poll = xiaomi_url(data["lp"], "account.xiaomi.com")
    seconds = min(300, int(data["timeout"]))
    if seconds < 1:
        raise PairingError("小米返回了无效的二维码。")
    image = get(session, data["qr"], "account.xiaomi.com", timeout=10)
    image.raise_for_status()
    try:
        return qr_bitmap(image.content), poll, seconds
    except OSError:
        raise PairingError("无法读取小米返回的二维码图片。") from None


def confirm_qr(session, poll, deadline, cancelled=None):
    while (remaining := deadline - time.monotonic()) > 0:
        if cancelled is not None and cancelled():
            raise PairingError("米家授权已取消。")
        try:
            response = get(session, poll, "account.xiaomi.com", timeout=(5, min(30, remaining)))
        except requests.exceptions.SSLError:
            raise PairingError("小米账号 HTTPS 证书验证失败。") from None
        except (requests.Timeout, requests.ConnectionError):
            response = None
        if response is not None:
            status = response.status_code
            if status == 200:
                try:
                    auth = account_json(response)
                except ValueError:
                    raise PairingError("小米返回了无法读取的扫码结果。") from None
                if auth.get("location") and auth.get("ssecurity") and auth.get("userId"):
                    return service_credentials(session, auth)
            elif status not in (204, 403, 408, 429) and status < 500:
                raise PairingError(f"小米未接受本次扫码请求（HTTP {status}）。请重新扫码。")
        time.sleep(min(1, max(0, deadline - time.monotonic())))
    raise PairingError("二维码已过期。请重新运行扫码工具。")


def service_credentials(session, auth):
    try:
        response = get(session, auth["location"], "api.io.mi.com", timeout=10,
                       headers={"Content-Type": "application/x-www-form-urlencoded"})
        response.raise_for_status()
    except requests.RequestException:
        raise PairingError("扫码已确认，小米凭证交换失败。请检查网络后重新扫码。") from None
    token = response.cookies.get("serviceToken") or session.cookies.get("serviceToken")
    if not token:
        raise PairingError("小米未返回授权凭证。")
    return str(auth["userId"]), auth["ssecurity"], token


class XiaomiHome:
    def __init__(self, session, region, auth):
        self.session = session
        self.base = "https://" + ("" if region == "cn" else region + ".") + "api.io.mi.com/app"
        self.user_id, self.security, self.token = auth
        agent = "".join(random.choices(string.ascii_lowercase, k=18))
        identifier = "".join(random.choices("ABCDE", k=13))
        self.agent = f"{agent}-{identifier} APP/com.xiaomi.mihome APPV/10.5.201"

    def api(self, path, data):
        nonce = os.urandom(8) + int(time.time() // 60).to_bytes(4, "big")
        key = hashlib.sha256(base64.b64decode(self.security) + nonce).digest()
        signed_nonce = base64.b64encode(key).decode("ascii")

        def sign(form):
            parts = ["POST", path, *(f"{k}={v}" for k, v in form.items()), signed_nonce]
            return base64.b64encode(hashlib.sha1("&".join(parts).encode()).digest()).decode("ascii")

        def crypt(payload):
            return ARC4.new(key, drop=1024).encrypt(payload)

        fields = {"data": json.dumps(data, separators=(",", ":"))}
        fields["rc4_hash__"] = sign(fields)
        fields = {k: base64.b64encode(crypt(v.encode())).decode("ascii") for k, v in fields.items()}
        fields.update(signature=sign(fields), ssecurity=self.security, _nonce=base64.b64encode(nonce).decode("ascii"))
        response = self.session.post(self.base + path, params=fields, timeout=12, allow_redirects=False, headers={
            "Accept-Encoding": "identity", "User-Agent": self.agent, "Content-Type": "application/x-www-form-urlencoded",
            "x-xiaomi-protocal-flag-cli": "PROTOCAL-HTTP2", "MIOT-ENCRYPT-ALGORITHM": "ENCRYPT-RC4",
        }, cookies={
            "userId": self.user_id, "yetAnotherServiceToken": self.token, "serviceToken": self.token,
            "locale": "en_GB", "timezone": "GMT+02:00", "is_daylight": "1", "dst_offset": "3600000",
            "channel": "MI_APP_STORE",
        })
        response.raise_for_status()
        result = json.loads(crypt(base64.b64decode(response.content)))
        if result.get("code", 0) != 0 or not isinstance(result.get("result"), dict):
            raise PairingError("米家设备列表读取失败。请确认米家地区后重试。")
        return result["result"]

    def devices(self):
        owned = self.api("/v2/homeroom/gethome", {
            "fg": True, "fetch_share": True, "fetch_share_dev": True, "limit": 300, "app_ver": 7,
        })
        counts = self.api("/v2/user/get_device_cnt", {"fetch_own": True, "fetch_share": True})
        homes = {(int(home["id"]), int(self.user_id)) for home in owned.get("homelist") or []}
        for home in (counts.get("share") or {}).get("share_family") or []:
            homes.add((int(home["home_id"]), int(home["home_owner"])))
        for home_id, user_id in sorted(homes):
            result = self.api("/v2/home/home_device_list", {
                "home_owner": user_id, "home_id": home_id, "limit": 200,
                "get_split_device": True, "support_smart_home": True,
            })
            yield from result.get("device_info") or []


def candidate(device):
    if not isinstance(device, dict):
        return None
    did = str(device.get("did", ""))
    token = str(device.get("token") or "")
    model = str(device.get("model") or "")
    if (not re.fullmatch(r"[0-9]{1,10}", did) or not 0 < int(did) <= 0xffffffff or
            not re.fullmatch(r"[0-9a-fA-F]{32}", token) or not re.fullmatch(r"[a-zA-Z0-9._-]{1,47}", model) or
            not SWITCH_TYPES.intersection(model.lower().split(".")[1:])):
        return None
    try:
        ip = str(ipaddress.IPv4Address(device.get("localip") or "0.0.0.0"))
    except (ipaddress.AddressValueError, TypeError):
        ip = ""
    name = "".join(c for c in str(device.get("name") or model) if c.isprintable()).strip() or model
    name = name.encode()[:47].decode("utf-8", errors="ignore").rstrip()
    return {"id": int(did), "token": token.lower(), "model": model, "ip": ip, "name": name}


def pair(send, session, region):
    run = send({"op": "start"})["run"]
    finished = False

    def step(op, **args):
        return send({"op": op, "run": run, **args})

    try:
        (size, bitmap), poll, seconds = make_qr(session)
        deadline = time.monotonic() + seconds
        step("qr", size=size, seconds=seconds)
        # Keep each hidden console line short enough for the USB console's receive buffer.
        for pos in range(0, len(bitmap), 72):
            step("qr_chunk", hex=bitmap[pos:pos + 72].hex())
        print("请用米家 App 扫圆屏上的授权码并确认。", flush=True)
        auth = confirm_qr(session, poll, deadline)
        step("verify")
        print("已确认授权。圆屏正在读取局域网设备的开关状态。", flush=True)
        checked = set()
        found = 0
        for device in XiaomiHome(session, region, auth).devices():
            plug = candidate(device)
            if plug is None or plug["id"] in checked:
                continue
            reply = step("probe", **plug)
            if reply["full"]:
                break
            if reply["reachable"]:
                checked.add(plug["id"])
                found += 1
            if found == 16:  # the round screen's setup list
                break
        synced = step("ready")["synced"]
        finished = True
        if found:
            print(f"已识别 {found} 台局域网设备，控制列表已同步 {synced} 台。")
            if synced < found:
                print("控制列表已满。可用 USB 工具删除不用的设备，再扫码同步。")
        else:
            print("没找到可添加的设备。请确认米家地区，以及设备和圆屏是否在同一局域网。")
    finally:
        if not finished:
            try:
                step("failed")
            except (Exception, SystemExit):
                pass  # the round screen may already have closed the setup session


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", choices=REGIONS, default="cn", help="米家地区，默认 cn（中国大陆）")
    parser.add_argument("--port", help="同时连接多台圆屏时指定 USB 端口")
    args = parser.parse_args()
    from devices import Console, command, default_port

    try:
        console = Console(args.port or default_port())
        try:
            time.sleep(0.3)  # let the USB console settle after opening the port
            with requests.Session() as session:
                pair(lambda body: command(console, "homeswitch.mijia", body, secret=True), session, args.server)
        finally:
            console.s.close()
    except KeyboardInterrupt:
        parser.exit(1, "\n已取消米家授权。\n")
    except PairingError as exc:
        parser.exit(1, f"{exc}\n")
    except (requests.RequestException, KeyError, ValueError, TypeError):
        # A provider error or URL may contain session data.
        parser.exit(1, "米家授权或设备读取失败。请确认网络和米家地区后重试。\n")
    except OSError:
        parser.exit(1, "无法访问圆屏。请检查 USB 连接，并在家电开关中点「添加设备」。\n")
    except SystemExit as exc:
        message = {"YK_ERR SETUP_CLOSED": "请先在圆屏点「添加设备」，再运行扫码工具。",
                   "YK_ERR WIFI_NOT_READY": "请先让圆屏连上家里的 Wi-Fi。",
                   "YK_ERR UNKNOWN_COMMAND": "请更新圆屏的家电开关固件后重试。"}.get(exc.code)
        if message:
            parser.exit(1, message + "\n")
        raise


if __name__ == "__main__":
    main()
