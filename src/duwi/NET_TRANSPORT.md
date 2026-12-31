# src/duwi 网络传输层（纯 C++17 + OpenSSL）

网络传输层提供阻塞 HTTP/1.1+TLS 与 RFC6455 WebSocket 客户端，错误类型统一为
`TransportError`/`TransportErrorKind`；与 `README.md` 中的协议原语同属 SDK-free 的
`src/duwi` 层，不依赖 connectedhomeip。测试使用 `tests/TestSupport.h` 共享断言框架。

| 文件 | 内容 |
|---|---|
| `TransportError.h` | `TransportErrorKind` / `TransportError`（两个客户端共用的错误类型；原 `NetError.h` 已重命名） |
| `Url.h/.cpp` | `Url`、`ParseUrl`、`QueryEscape`、`PathEscape`、`EncodeQuery` |
| `HttpClient.h/.cpp` | 阻塞 HTTP/1.1 客户端（http/https，GET/POST/PUT/DELETE 及任意 token 方法） |
| `WebSocketClient.h/.cpp` | 阻塞 RFC 6455 客户端（ws/wss） |
| `NetInternal.h/.cpp` | 内部实现：deadline、poll socket、TLS 握手/校验证书、HTTP 响应头解析。**不是公共 API** |
| `tests/test_net_transport.cpp` | 回环测试（HTTP/WS 本地 server + 运行时自签证书的 TLS） |

公共头不 include OpenSSL；OpenSSL 类型只出现在 `.cpp`。唯一的非标准依赖是
`libssl`/`libcrypto`（与既有 Crypto 原语相同）。

## 与 Go 基线核对过的契约

来源（dxh.homekit.core 实际实现，非 README）：

* `src/internal/smarthome/apiservice/module.go` `apiRequest()`：
  - `url := duwiApiURL + method`（**直接拼接**，两者之间没有额外 `/`；生产 apiUrl 为
    `https://homeapi.duwi.com.cn/smarthome/v1`，调试为 `http://8.140.128.174:8000/smarthome/v1`）。
  - GET：参数放进 `req.URL.Query()` 后 `q.Add(k,v)`，`req.URL.RawQuery = q.Encode()` →
    即 Go `url.Values.Encode`：key 按字节序、key/value 都 QueryEscape、空格作 `+`。
  - POST/PUT/DELETE：`Content-Type: application/json; charset=UTF-8`，body 为调用方 JSON 字节。
  - 每次请求的 header：`appkey,time,appVersion,clientVersion,clientModel,sign`，除
    `/account/login`、`/account/hostlogin` 外还有 `accessToken`。**这些 header 由调用方传入**，
    传输层不生成、不写日志（`CloudApi` 仅在失败时记录 method/path 与错误文本，不记录凭据）。
  - `client := &http.Client{Transport: d.requestTR, Timeout: 5 * time.Second}`：**每次调用 5 秒总超时**。
  - Go 的 Transport 把 `TLSClientConfig.InsecureSkipVerify` 设为 true——这是 v2 明确禁止复制的缺陷。
* `src/internal/smarthome/apiservice/account.go` HostLogin（POST `/account/hostlogin`）等。
* `src/internal/smarthome/rpsservice/module.go`：
  - `url.URL{Scheme: rpsScheme, Host: rpsHost, Path: "/"}`；生产 `wss://ws.duwi.com.cn:32012/`。
  - `ReadMessage` 前设 120 秒 read deadline；每 20 秒发文本 `KEEPALIVE`。
  - 文本帧业务协议 `LINK ...` / `BIND ...` / `KEEPALIVE` / `CLOSE` 及 JSON 解析不归本层。
  - 基线同样 `InsecureSkipVerify: true`，不复制。
* 实测 Go 基线（一次性 /tmp 程序，未入库）：`apiRequest` 在 `http.NewRequest` 之后才给
  `req.Body` 赋值，因此 Go 实际用 `Transfer-Encoding: chunked` 发送 POST/PUT/DELETE 的 body
  （POST/PUT 空 body 也 chunked；DELETE 无 body 时不带 CL/TE）。本实现统一用
  `Content-Length` 发送请求体（合法的 HTTP/1.1；DUWI 服务端接受）。不实现请求 chunked 编码。

## 公共 API 速览

```cpp
#include "duwi/HttpClient.h"
#include "duwi/WebSocketClient.h"

// ---- HTTP -----------------------------------------------------------------
struct HttpHeader { std::string name, value; };
using HttpHeaders = std::vector<HttpHeader>;

struct HttpRequest { std::string method = "GET"; std::string url;
                     HttpHeaders headers; std::string body; };

struct HttpResponse { int statusCode; std::string reasonPhrase, httpVersion;
                      HttpHeaders headers; std::string body;
                      std::optional<std::string> Header(std::string_view) const; // 大小写不敏感
                      bool HasHeader(std::string_view) const; };

struct HttpOptions {
    std::chrono::milliseconds connectTimeout{5000}, writeTimeout{5000},
                              readTimeout{5000}, totalTimeout{5000};   // 都须 > 0
    std::size_t maxResponseHeaderBytes{64*1024}, maxResponseBodyBytes{8*1024*1024};
    std::string caFile, caPath;   // 额外信任锚（只增加，不会关闭校验）
};

struct HttpResult { HttpResponse response; TransportError error;
                    bool ok() const; explicit operator bool() const; };

class HttpClient {
    HttpResult Send(const HttpRequest&) const;
    HttpResult Get(url, headers = {}) const;
    HttpResult Post(url, headers, body) const;   // 也有 Put/Delete
};

// ---- WebSocket ------------------------------------------------------------
struct WebSocketOptions { connectTimeout{15000}, writeTimeout{10000}, readTimeout{120000};
                          maxMessageBytes{4*1024*1024}, maxHandshakeHeaderBytes{64*1024};
                          caFile, caPath; };
enum class WebSocketMessageType { Text, Binary };
enum class WebSocketReceiveStatus { Message, Closed, Timeout, Error };
struct WebSocketReceiveResult { status; WebSocketMessage message{type,data};
                                std::uint16_t closeCode; std::string closeReason;
                                TransportError error; bool ok() const; };

class WebSocketClient {
    TransportError Connect(std::string_view url);         // ws:// or wss://
    TransportError SendText(std::string_view);
    TransportError SendBinary(std::string_view);
    WebSocketReceiveResult ReceiveMessage(timeout = 0);   // 0 → options.readTimeout
    WebSocketReceiveResult ReceiveText(timeout = 0);      // binary → Error(ProtocolError)，连接仍可用
    void Close();                                        // 幂等、线程安全
    bool IsConnected() const noexcept;
};
```

`TransportError{kind, systemError, message}`、枚举 `TransportErrorKind`
（`InvalidArgument, UnsupportedScheme, DnsFailure, ConnectFailed, TlsFailure, Timeout,
WriteFailed, ReadFailed, ConnectionClosed, ProtocolError, ResponseTooLarge,
MessageTooLarge, NotConnected, Internal`）与 `ToString()` 在 `TransportError.h`。

## 行为约定（集成者必读）

* **HTTP 状态不是传输错误**：任何状态码（含 4xx/5xx）都使 `HttpResult::ok()==true`，
  `response.statusCode` 原样交给上层；业务层自己解析 code。
* **一次 Send 一条连接**：总是发送 `Connection: close`，读完响应即关；不支持 keep-alive/连接池。
  `HttpClient` 方法 const、内部无可变共享状态，可在多个 worker 线程共享同一对象并发调用。
* 请求头 `Connection`、`Content-Length`、`Transfer-Encoding` 由客户端管理，调用方传入会
  `InvalidArgument`；`Host` 可覆盖；header 名须是 RFC 7230 token，value 不得含 CR/LF/NUL。
* 不自动加 `User-Agent`/`Accept-Encoding: gzip`，不自动解压，不跟随 3xx（3xx 作为普通响应返回）。
* 超时：`totalTimeout` 是单次 Send 的绝对上限（默认 5s，对齐 Go 的 `http.Client.Timeout`）；
  `connectTimeout` 覆盖 TCP connect + TLS handshake；`readTimeout` 分别作用于响应头读取和响应体
  读取；`writeTimeout` 覆盖整段请求写出。`connectTimeout` 不约束 `getaddrinfo()`（POSIX 无便携超时）。
* 限制：响应头总字节（含状态行/中间 1xx 头）> `maxResponseHeaderBytes` → `ResponseTooLarge`；
  响应体（解码后、chunked 累计）超过 `maxResponseBodyBytes` 同理；这两类检查也覆盖
  chunked trailer 和 close-delimited body。chunked 只支持单个 `chunked` 作为最后一个编码。
* 响应解析：`HTTP/1.0`/`HTTP/1.1`；头名大小写不敏感查找；`Content-Length`（重复但一致的
  值允许，冲突/非数字 → ProtocolError）；`Transfer-Encoding: chunked`（含 chunk extension、
  trailer）；无 CL/TE 时读到 EOF（`Connection: close`）；1xx（除 101）跳过；HEAD/204/304 不读 body。
* WebSocket：握手校验 101 + `Upgrade: websocket` + `Connection` 含 `upgrade` +
  `Sec-WebSocket-Accept == base64(SHA1(key+GUID))`；不请求也不接受扩展/子协议
  （服务端回 `Sec-WebSocket-Extensions`/`Sec-WebSocket-Protocol` → ProtocolError）。
  客户端帧总是 masked；接收：text/binary/分片重组/close/ping（自动 pong）/pong 忽略；
  RSV 位、服务端 masked 帧、非法 UTF-8 text、非法 opcode → ProtocolError；
  超过 `maxMessageBytes`（收/发）→ `MessageTooLarge`。**不支持** permessage-deflate、子协议。
* `ReceiveMessage` 返回 `Timeout`/`Error` 后连接不可再用（可能已消费半个帧），
  调用方应 `Close()` 后重新 `Connect()`。收到对端 Close 返回 `Closed`（`closeCode`，
  无状态码时为 1005）并自动回 Close。`Close()` 会尽力发 Close(1000) 再 shutdown。
* WebSocket 线程：一个线程阻塞 `ReceiveMessage` 时，另一个线程可 `SendText`/`SendBinary`/`Close`；
  发送之间互斥；`Close()` 可在任意线程调用并唤醒阻塞中的 Receive。`Connect()` 应由控制线程调用
  （会先 Close 旧连接）。对象析构时其他线程必须已退出。SSL_* 调用用互斥串行化并在 poll 时放锁
  （OpenSSL 不允许两个线程同时调用同一 SSL 对象，但串行化的 SSL_read/SSL_write 交替是允许的）。
* TLS：`SSL_VERIFY_PEER` 始终开启；DNS 名走 SNI + `SSL_set1_host`，IP 字面量走
  `X509_VERIFY_PARAM_set1_ip_asc` 且不发 SNI；`caFile`/`caPath` **只追加**信任锚；
  最低 TLS 1.2；ALPN 只提供 `http/1.1`。**没有**任何关闭证书/主机名校验的选项或字段。
* `caFile`/`caPath` 为空时用 OpenSSL 默认信任库（`SSL_CTX_set_default_verify_paths`）。
* URL：只接受绝对 `http/https/ws/wss`；拒绝无 scheme、userinfo、IPv6 未加 `[]`、控制字符/空格、
  非法 `%XX`；fragment 丢弃；path 原样使用（**不会**对已给出的 path/query 再编码——调用方需先
  用 `PathEscape`/`EncodeQuery` 处理）。`EncodeQuery` 与 Go `url.Values.Encode` 一致。
  `Url::HostHeader()` 默认端口仅在显式写出时带 `:port`；IPv6 加 `[]`。

## 与 Go 基线的有意差异

1. TLS 不再 `InsecureSkipVerify`（设计要求）。
2. 请求 body 用 `Content-Length` 而不是 Go 的 `Transfer-Encoding: chunked`（见上）。
3. 不自动加 Go 默认的 `User-Agent` 与 `Accept-Encoding: gzip`，不自动解压；不跟随重定向。
4. 每次 Send 新建连接（无 idle 连接池）；RPS 的读超时、KEEPALIVE 节奏、重连由上层负责，
   本层只提供 options 与阻塞调用。

## 信号 / 可移植性注意

* **Linux 上 OpenSSL 的 socket BIO 用 `write()`，对端断开可能触发 SIGPIPE**（Linux 没有
  `SO_NOSIGPIPE`）。`ConnectTcp()` 在首次连接时用 `std::call_once` 执行一次
  `sigaction(SIGPIPE, SIG_IGN)`（进程级）。这是单进程程序的合理选择，但**会覆盖进程原本的
  SIGPIPE 处置**；使用本层的程序不要依赖 SIGPIPE 的默认终止行为。非 TLS 的 send 另用
  `MSG_NOSIGNAL`/macOS `SO_NOSIGPIPE`。
* 只使用 POSIX socket + poll + getaddrinfo + OpenSSL 1.1.1+/3.x 的公开 API；无 `in6_addr`
  zone id 支持（`fe80::1%eth0` 形式会被 `ParseUrl` 拒绝）。代码按 Linux aarch64 / glibc 与
  macOS 编写，但**实际只在 macOS arm64 上编译运行过**，目标 Linux ARM 尚未验证。
* `getaddrinfo` 不受 connectTimeout 约束（阻塞调用）；DNS 故障会表现为 `DnsFailure`。
* 未实现：HTTP keep-alive/pool、HTTP/2、代理、重定向跟随、gzip 解压、WebSocket 扩展/子协议、
  写超时专项测试、connectTimeout 的真实慢连接测试（本地无可靠黑洞地址）、Linux 实机测试。

## 编译与测试

```sh
# macOS（Homebrew OpenSSL）
c++ -std=c++17 -Wall -Wextra -Werror -pedantic -I src \
    tests/test_net_transport.cpp \
    src/duwi/Url.cpp src/duwi/NetInternal.cpp \
    src/duwi/HttpClient.cpp src/duwi/WebSocketClient.cpp \
    -I/opt/homebrew/opt/openssl/include -L/opt/homebrew/opt/openssl/lib \
    -lssl -lcrypto -pthread -o out/tests/dxh-net-transport-tests
out/tests/dxh-net-transport-tests

# Linux（OpenSSL 在默认路径）
c++ -std=c++17 -Wall -Wextra -Werror -pedantic -I src \
    tests/test_net_transport.cpp \
    src/duwi/Url.cpp src/duwi/NetInternal.cpp \
    src/duwi/HttpClient.cpp src/duwi/WebSocketClient.cpp \
    -lssl -lcrypto -pthread -o out/tests/dxh-net-transport-tests
out/tests/dxh-net-transport-tests
```

`tests/run_host_tests.sh` 已接入网络套件（第 7/8 步）；`scripts/test.sh`
只保留无 OpenSSL 的核心宿主套件，尚未接入网络层。

测试只用 127.0.0.1 回环（HTTP server 绑定端口 0）与假值；TLS 用运行时在 /tmp 生成的自签证书
（SAN `IP:127.0.0.1`，测试结束删除），不提交证书/私钥。

本机（macOS arm64，Apple clang，OpenSSL 3.6.3）结果：

* 正常：`689 checks, 0 failure(s)`（约 4–5 秒）
* `-fsanitize=address,undefined`：`689 checks, 0 failure(s)`
* `-fsanitize=thread`：`689 checks, 0 failure(s)`

覆盖：URL 解析/编码（Go golden）、HTTP GET+query、POST/PUT/DELETE body、header、chunked、
close-delimited、1xx、204/304/HEAD、大小限制、超时/连接拒绝/DNS/对端断开、畸形响应、
并发 Send；WebSocket 握手（含 7 种坏握手拒绝）、文本/二进制/分片/ping-pong、Close 码、
读超时、非法帧、重连、并发收发/唤醒、大消息（>65535 走 64 位长度）；TLS：自签证书链校验、
CA 可信成功、无 CA 失败、hostname 不匹配失败、SNI 记录、wss echo 与 wss 并发读写。
