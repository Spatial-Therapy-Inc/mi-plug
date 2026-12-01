# 米家授权服务

`tikpal-mijia.service` 使用独立的 Python 虚拟环境，通过 `MIJIA_LISTEN_HOST` 配置 ECS 的监听地址。服务只接受 IPv4 回环地址，默认部署监听 `127.0.0.1:8787`。正式部署由 Caddy 将 `https://mijia.tikpal.cn/mijia/v1/pairing` 转发到它，`GET /healthz` 检查进程状态。

## Tikpal Voice 登记

服务维护人员在服务器的 `/etc/tikpal-mijia/device-keys.json` 为每台 Tikpal Voice 登记独立的随机密钥。通过 USB 隐藏参数命令 `homeswitch.mijia.configure` 写入正式 HTTPS `url`、该台设备的服务密钥 `password` 和可选的米家 `region`（默认 `cn`）。固件将配置保存在应用的 NVS 命名空间 `yk_homeswitch` 的 `mijia_https` 项中，使用系统证书验证 HTTPS 域名。服务密钥只能访问登记设备自身的授权会话，凭据更换时重新登记。

内测网络无法解析域名时，可额外登记 ECS 的 IPv4 `address`。连接使用该地址，TLS 验证、SNI 和 HTTP Host 均继续使用 `url` 中的域名。ECS 地址变化后需更新这项登记。

独立 IP 内测入口可使用 Caddy 的 `tls internal`，证书须包含 IP 类型的 SAN。IP 站点复用米家代理规则，并可将该 IP 配置为 `default_sni`，供省略 SNI 的客户端选择 IP 证书。从 Caddy 通过可信的管理连接取得 CA 公钥证书后，先用 `homeswitch.mijia.ca` 暂存 `ca`（Base64 编码的 DER），再通过隐藏参数登记 IP 形式的 HTTPS `url` 和 `local_ca: true`。应用只对该次登记使用该 CA，并继续校验服务器证书和 IP。配置域名时省略 `local_ca` 即恢复系统 CA。

这一路径的 `Authorization: Bearer <device-key>` 固定绑定到登记的圆屏，服务忽略请求体中的设备标识。圆屏发起 `start` 时携带本次随机 `attempt`，重复请求复用同一次会话。领取设备时以 `offset` 分页，服务提供下一页的 `next`。凭据只通过 USB 隐藏参数或 HTTPS 传递。

## 可选的设备 API 网关接入

设备 API 每次先验证 Tikpal 设备令牌、应用和米家授权能力，再以 HTTPS 转发。网关带上 `Authorization: Bearer <gateway-key>`，并在请求体里设置由已验证应用、当前绑定账号和设备共同派生的 `device`。网关密钥留在服务端。设备客户端提供的 `device` 字段应由网关覆盖。

- `{"op":"start","device":"…","region":"cn"}` 创建本次授权，返回 `session` 和 `phase`。
- `{"op":"poll","device":"…","session":"…"}` 读取同一设备发起的会话。阶段为 `starting`、`scan`、`authorized`、`ready` 或 `failed`。扫码阶段返回 `seconds` 及 `qr: {size,hex}`，二维码位图按行、高位在前打包。完成阶段返回经过筛选的 `devices`，包含局域网读设备所需字段。
- `{"op":"close","device":"…","session":"…"}` 在领取设备列表或取消时结束会话。

设备列表在服务内存中保留 60 秒。设备 API 转发响应时禁用缓存，并从访问日志和错误跟踪中排除请求认证头、二维码图案和设备凭据。圆屏收到列表后按设备编号和 token 验证局域网访问，再写入控制列表。
