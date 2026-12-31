# src/duwi — DUWI 协议原语（SDK 无关 / 纯 C++）

按 `docs/DESIGN.md` v2 的 `src/duwi` 职责边界，把 Go 基线
(`/Volumes/work/Program/dxh.homekit.core`) 中可复用的协议**纯函数**移植为
C++17，并提供阻塞式 HTTP/WebSocket 客户端。整个目录没有 connectedhomeip 头文件；
纯函数文件无网络 I/O、无后台线程，传输客户端不自行创建重连/轮询线程。

## 文件与职责

| 文件 | 内容 |
|---|---|
| `Crypto.h/.cpp` | hex、MD5、AES-CBC/PKCS#7；DUWI 的 key/IV 约定（key=hexDecode，IV=MD5(key)） |
| `Json.h/.cpp` / `JsonValue.h/.cpp` | `JsonQuote()`（Go 风格字符串转义）与保序 JSON 解析/序列化 |
| `Signatures.h/.cpp` | HostLogin `authCode`、API `computationalSign`、RPS LINK/BIND 文本帧 |
| `Mqtt.h/.cpp` / `MqttCodec.h/.cpp` / `MqttClient.h/.cpp` | MQTT clientId/username/password 派生与 topics、MQTT 3.1.1 编解码、自研阻塞客户端（重连/订阅 5 主题） |
| `UdpPackage.h/.cpp` | LAN UDP 帧 `SerializeUdpPackage` / `ParseUdpPackage` 与构造器 |
| `ApiPayloads.h/.cpp` | `/device/batchCommandOperate`、`/deviceGroup/batchCommandOperate` JSON 体（Go 字段顺序） |
| `Url.h/.cpp` / `TransportError.h` | URL 解析与编码；HTTP/WebSocket 共用 `TransportError`/`TransportErrorKind` |
| `HttpClient.h/.cpp` / `WebSocketClient.h/.cpp` / `NetInternal.h/.cpp` | 阻塞 HTTP/1.1+TLS、RFC6455 ws/wss；`NetInternal` 为内部实现（详见 `NET_TRANSPORT.md`） |
| `CloudApi.h/.cpp` | 云 HTTP API：登录/token/设备/群组/批量命令（凭据/URL 注入） |

对应的 Go 事实来源（实现，不是 README）：
`internal/lan/internal/udp/udp_package.go`、`udp_service.go`、
`udp_command_handler.go` 的 `encryptionMessage` 附近；`internal/smarthome/apiservice/{module,account,device,device_group}.go`；
`internal/smarthome/rpsservice/module.go`；`internal/cloud/module.go` 的
`generatePassword`；`internal/cloud/internal/{publish,subscribe}_handler.go`；
`pkg/utils/crypto/crypto.go`；`pkg/utils/md5/md5.go`。

## 依赖与编译

外部依赖是 **OpenSSL libcrypto/libssl**（`Crypto.*` 只用 EVP：`EVP_Digest`、
`EVP_aes_*_cbc`、`EVP_CIPHER_CTX_*`，需要 OpenSSL ≥ 1.1 的默认 provider；
`HttpClient`/`WebSocketClient`/`NetInternal` 使用 TLS/socket；生产 GN 构建链接 SDK
自带的 BoringSSL）。OpenSSL 头文件只出现在 `.cpp` 内，公共头不依赖 OpenSSL。

```sh
# macOS（Homebrew OpenSSL 3）
c++ -std=c++17 -Wall -Wextra -Werror -pedantic -I src \
    tests/test_duwi_protocol.cpp \
    src/duwi/Crypto.cpp src/duwi/Json.cpp src/duwi/Signatures.cpp \
    src/duwi/Mqtt.cpp src/duwi/UdpPackage.cpp src/duwi/ApiPayloads.cpp \
    -I/opt/homebrew/opt/openssl/include -L/opt/homebrew/opt/openssl/lib -lcrypto \
    -o out/tests/dxh-duwi-protocol-tests

# Linux（libssl-dev 在默认路径）
c++ -std=c++17 -Wall -Wextra -Werror -pedantic -I src \
    tests/test_duwi_protocol.cpp \
    src/duwi/Crypto.cpp src/duwi/Json.cpp src/duwi/Signatures.cpp \
    src/duwi/Mqtt.cpp src/duwi/UdpPackage.cpp src/duwi/ApiPayloads.cpp \
    -lcrypto -o out/tests/dxh-duwi-protocol-tests
```

## 从 Go 移植的精确约定

- **HostLogin** `authCode = UPPER(MD5hex(hostSequence + randomCode + hostSecretKey))`；
  本模块输出大写的 32 位 hex。注意它与下面 API 的 `sign` 大小写不同。
- **API common sign**（`ApiRequestSign`）：`GET` 有参数 → 把参数按 key 字节序排序为
  `k=v&k=v...`（值**不做 URL 编码**）后接 `appSecret + timestamp` 取 MD5 小写；
  `GET` 无参数 → MD5(`appSecret + timestamp`)；`POST/PUT/DELETE` 有 body →
  MD5(`body + appSecret + timestamp`)，body 为空/缺失按 Go 用字面量 `{}`；
  其他 requestType 返回 nullopt。`timestamp` 是调用方给的十进制毫秒字符串。
- **RPS**：`LINK` sign = md5 小写(`clientID + rpsSecretKey + timeMs`)，
  JSON 字段顺序 `clientID, appKey, time, sign`，前缀 `"LINK "`；`BIND` 没有 sign，
  只有 `accessToken, houseNo`，前缀 `"BIND "`；另有 `CLOSE` / `KEEPALIVE`。
- **MQTT**：`clientId = "duwi_host_" + hostSequence + "_" + unixMillis`；
  `username = "duwi_host_0_" + hostSequence`；
  `password = UPPER_HEX(AES-CBC/PKCS7(clientId, key=hexDecode(hostSecretKey),
  IV=MD5(key)))`。topic 用 `productModel + hostSequence`，见 `MqttTopics`
  （6 个 publish + 5 个 subscribe，逐字照 Go）。
- **LAN AES**：与 MQTT 相同约定（`key = hexDecode(lanSecretKey)`，`IV = MD5(key)`）；
  `DuwiAesEncrypt/DuwiAesDecrypt` 即此。Go 的 PKCS#7 去填充不校验，
  本实现会校验 pad 并返回错误（合法密文结果一致，损坏密文报错而非静默截断）。
- **UDP 帧**：`FAAF` + 1 字节 `[version|msgType|reserved|payloadLenByteCount]`
  （每 2 bit，高位在前）+ MessageID 2B + DeviceID 6B + 大端长度（0..3B）+
  payload + `FBBF`。MessageID/DeviceID 用大写 hex 字符串（4 / 12 个 hex 字符）。
  `ParseUdpPackage` 的错误顺序与 Go 相同：<13B、header、长度字段不足、
  payload 长度不匹配、footer 不匹配；**footer 之后的多余字节和 Go 一样忽略**，
  且和 Go 一样只在“该位置还剩 2 字节”时才检查 footer。
- **batchCommandOperate JSON**：`houseNo, deviceNo|deviceGroupNo, commands`
  的顺序与 Go struct 字段一致；`commands` 元素是调用方已序列化的 JSON 片段，
  原样嵌入（本模块不做 JSON 解析）。

## 与 Go 基线的有意差异 / 注意点

1. **空 payload 的长度位宽**：Go 的 `calcPayloadLenByteCount(nil)` 返回 1，但
   `NewUDPPackage(…, nil, …)` 的 `ToBytes()` 在 payload 为空时不会写长度字段，
   导致它自己 `ResolveUDPPackage` 也解析失败。本移植的
   `UdpPayloadLengthByteCount(0)` 返回 0（`MakeUdpPackage` 用 0），空 payload
   的帧可被自己的 parser 解析；非空 payload 的长度位宽与 Go 完全相同。
   心跳包 / 应答包原本就是（Go 代码里显式）0 位宽。
2. **Serialize 的输入校验**：`SerializeUdpPackage` 会拒绝
   `payloadLenByteCount` 与实际 payload 长度不匹配、MessageID 不是 2 字节、
   DeviceID 不是 6 字节、payload > 0xFFFFFF 的输入（Go 的 `ToBytes` 不检查这些，
   会用 hex 拼出畸形帧）。合法输入与 Go 的字节输出一致。
3. **其他模块**：HostConfig 的 base64/AES 解密在 `src/platform/HostConfig.*`；
   JSON 解析/序列化见 `JsonValue.*`，MQTT 3.1.1 客户端见 `MqttClient.*`，
   HTTP/HTTPS 与 WebSocket 客户端见 `HttpClient.*`/`WebSocketClient.*`（`NET_TRANSPORT.md`），
   云 API 封装见 `CloudApi.*`；HostRuntime 状态机/重试在 `src/host/`。
   `UdpPackage` 的 payload 是字节层，加密 JSON 的加解密由
   `DuwiAesEncrypt/DuwiAesDecrypt` + 调用方组合完成。

`tests/test_duwi_protocol.cpp` 使用 `tests/TestSupport.h` 的共享断言框架；文件头注释里有
完整编译命令。黄金向量用
`/usr/local/go/bin/go` 在 /tmp 模块中从真实 Go 实现跑出（未提交 Go 产物）。
测试里所有 key/secret 都是**测试假值**，没有生产凭据。

## 验证记录（本机 macOS arm64 / OpenSSL 3.6.3；2026-12-31 复跑）

- `tests/test_duwi_protocol.cpp`：`913 checks, 0 failure(s)`；同样通过 ASan/UBSan。
- 与 Go oracle 的临时差分（/tmp，未提交）：32,006 个随机/变异 UDP 帧的
  accept/reject 与字段逐一一致；签名、MQTT、AES、JSON 转义、batch JSON
  3,350 个随机用例全部一致。
