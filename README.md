# home-switch（家电开关）

Tikpal Voice 的扩展固件，在圆屏上开关家里的小米 Wi-Fi 设备（插座、台灯、风扇……）。开关控制通过局域网直连设备（miIO，UDP 54321）。

- 一台设备一页：点中间的大圆、或者短按侧键，开 / 关；左右滑换下一台。
- 点「添加设备」或按住侧键进入米家授权，扫码成功后设备自动同步到圆屏。
- 对 Yay 说「关掉台灯」，Yay 打开这个应用时带 `{"action":"off","device":"台灯"}`，进来直接关。
- 设备换了 IP（路由器重新分配），会在局域网里按设备编号找回来，自动记住新地址。

## 编译、写进圆屏

```bash
./kit build              # 编译，再跑主机测试
./kit install --slot 2   # USB 写进测试圆屏的位置 2，写完直接打开
```

## 添加设备

### 米家 App 扫码

已登记的内测圆屏直接连接 HTTPS 授权服务。打开「家电开关」并点「添加设备」，用米家 App 扫描圆屏上的授权码并确认。圆屏会自动验证和保存本地设备，完成后点「开始控制」。日常授权和控制均在圆屏操作。

### USB 备用授权

尚未登记 HTTPS 服务凭据的圆屏可使用电脑端工具。

1. 用 USB 连接电脑和圆屏。让圆屏连上设备所在的 Wi-Fi，打开「家电开关」，点「添加设备」或按住侧键。
2. 电脑上用 Python 3.9 或更新版本运行以下命令。地区默认中国大陆（`cn`），可用 `--server` 选择米家 App 当前地区。

   ```bash
   python3 -m pip install -r tools/requirements-mijia.txt
   python3 tools/mijia.py
   ```

3. 圆屏显示「米家扫码授权」后，用**米家 App** 的扫一扫扫圆屏，在米家内确认。
4. 圆屏显示识别进度和可控制的设备台数。点「开始控制」进入控制列表。同步结束后可以拔掉 USB。

电脑端复用 Xiaomi-cloud-tokens-extractor 的授权与设备读取协议，只在本次运行中持有小米会话。圆屏显示小米接口返回的二维码图案，按设备编号核对局域网响应，再用设备 token 只读查询开关状态。每次最多识别 16 台通过验证的设备，控制列表最多保存 8 台，已有设备会更新连接信息并保留本地名称。支持米家智能插座 3（`cuco.plug.v3`，开关属性 2 / 1）及能用默认属性或旧 miIO 协议读取开关的插座、灯、风扇等型号。

### USB 手动管理

用 USB 连接圆屏并打开「家电开关」，运行 `python3 tools/devices.py add|list|rename|remove|on|off`。手动添加需要 **IP、型号、token**，可用 Xiaomi-cloud-tokens-extractor 从自己的小米账号导出。列表满时，可通过 `remove` 腾出位置再扫码同步。

几点：

- **名字**照你会说的起（「台灯」「卧室的插座」）：Yay 按名字找设备，「台灯」也能找到「卧室的台灯」。
- **siid / piid** 是开关属性编号，插座、台灯、风扇大多是 2 / 1。不对的话可到 home.miot-spec.com 查询对应型号的 `on` 属性，再用 `tools/devices.py add` 输入原名和正确编号。
- 老款 miIO 插座（`chuangmi.plug.m1`、`v1`、`v3`，米家插线板）自动用老协议，siid / piid 不用管。
- 支持在圆屏所在局域网上可直连的 Wi-Fi 设备。
- 插座重新配网或重置以后 token 会变，要重新取、重新加（同名会覆盖）。
- 最多 8 台。

## 代码

| 文件 | 做什么 |
|---|---|
| `main/main.c` | 圆屏授权和控制界面、侧键、Yay 启动参数、设备管理及存储（NVS `yk_homeswitch`） |
| `tools/mijia.py`、`main/mijia.c` | 电脑端米家授权、USB 交接、临时候选设备和后台添加 |
| `main/mijia_net.c` | 已登记圆屏的 HTTPS 授权与同步 |
| `tools/mijia_service.py`、`deploy/` | ECS 上的授权服务和设备 API 网关接入约定 |
| `main/miio_lan.c` | UDP 收发：hello、一次请求和回答；换了 IP 时广播 hello 找回来 |
| `main/miio_proto.c` | miIO 报文：32 字节头、MD5 校验、AES-128-CBC（纯 C） |
| `main/plug_logic.c` | 设备清单、每种型号怎么开关、回答怎么读（纯 C） |
| `main/mjson.c`、`main/mp_crypto.c` | 小 JSON 读取器、MD5 / AES（纯 C） |
| `test/test_plug.c` | 主机测试：加密对标准向量，miIO 报文和 python-miio 的算法逐字节对 |
| `test/test_mijia.py` | 模拟米家授权、原始二维码读取和 USB 同步 |
| `tools/devices.py` | 备用：在电脑上经 USB 加、删、改名、列、开关设备 |

内测授权服务通过 HTTPS 向已登记的圆屏发放设备 token。使用 USB 管理时，token 通过不回显的参数传入。设备列表查询只返回名称、型号、地址和连接状态。

`devkit/` 是开发包（git 子模块），钉在一个版本上，别改它。
