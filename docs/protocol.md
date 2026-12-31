# 控制协议（基础版本 0，修订 3）

rdmachine 的客户端和服务端之间有两条连接：

- **控制连接**：TCP + TLS 1.3，默认端口 4100。登录、选择显示器、下发会话密钥、会话控制都走这里，本文描述的就是它。
- **画面连接**：rdaccel 自己的 UDP 传输（默认同为 4100 端口），画面、光标、键鼠、声音和剪贴板走这里。6.0.0 起只有 UDP：画面的 TCP 备用通道（控制端口加 1）删掉了，只在 Tailscale 里用时 UDP 总是通的（见[决定](decisions.md)的“范围收口”）。

控制连接先完成登录，再为这次会话生成一把新的 32 字节密钥和一个一次性令牌，经 TLS 交给客户端，客户端拿它们去建 rdaccel 连接。这样 rdaccel 每次都拿到新密钥，密码不会出现在 UDP 上，也不需要改 rdaccel（rdaccel 本身只有预共享密钥，没有前向保密和服务器身份）。

> **版本和兼容**（4.0.0 起）：`protocol` 是基础版本，固定为 0，两端必须一样；只有旧版本跟不上的改动才会换基础版本（没有计划）。在它之上兼容地加东西用**修订**：hello 和 server_hello 各带自己的 `revision`（没有就是 0，3.4 及更早），两边都按较小的那个用；修订 N 的功能只在协商出的修订不低于 N 时用，旧的一方没有这个功能，照常工作。修订加的字段和消息都是可选的，旧的一方忽略它们。所以新旧版本可以互连，不用两边同时升级。修订 0：3.4 及以前的一切（包括后来加的可选字段 `desktop`、`text_mode` 等）；修订 1：修订本身；修订 2：扩展桌面（见“扩展桌面”）；两者都从 4.0.0 起。修订 3：声音（见“声音”），4.4.0 起。实现在 `core/include/rdmachine/protocol.h`（`kProtocolRevision`、`NegotiatedRevision`）。

## 一次连接的完整流程

```text
客户端                                                    服务端
  │ ── TCP 连接 4100 ─────────────────────────────────────▶ │
  │ ◀═════════════ TLS 1.3 握手（服务端自签证书）══════════▶ │  客户端核对证书指纹（首次连接时让用户确认）
  │ ── hello {protocol, client_name, client_version} ─────▶ │
  │ ── auth {method:"password", username, password} ──────▶ │  三条一起发，服务端一条一条处理
  │ ── session_request {desktop} ─────────────────────────▶ │
  │ ◀── server_hello {protocol, server_name, auth_methods} ─ │
  │ ◀── auth_result {ok:true} ───────────────────────────── │  服务端用系统账号校验（PAM）
  │ ◀── session_ready {port, key, auth_token, desktop} ──── │  按 desktop 建虚拟显示器，生成 key + auth_token，
  │                                                          │  用 key 开 rdaccel Host 等待连接
  │                                                          │
  │ ══ rdaccel UDP：rda_udp_connect(host, port)，key 加密，auth_token 进 on_auth ══▶ │
  │ ◀══════════════════ 画面 / 光标 / 键鼠 / 剪贴板 ══════════════════════════════▶ │
  │                                                          │
  │ ── ping / pong（控制连接保活）────────────────────────── │
  │ ── bye {reason} ──────────────────────────────────────▶ │  双方关闭 rdaccel 会话和控制连接
```

控制连接在整个会话期间保持打开。任何一端关闭控制连接，另一端都要结束对应的 rdaccel 会话。

**少等几个来回**（7.6.0）：顺利的回答不影响客户端接下来说什么，所以核对完指纹就把 `hello`、`auth`、`session_request` 一起发出去，再按顺序读三个回答；以前每条都等上一条的回答。服务端本来就一条一条按顺序处理，和以前的任何版本都能这样连。登录被拒（密码不对、限流）时，服务端先回 `auth_result`，再把跟在后面的 `session_request` 当成不该来的（`unexpected`）并关闭；客户端读到的是登录的结果，报告的错误和以前一样；版本不一致（`incompatible`）也一样。两端的控制连接都开了 `TCP_NODELAY`：握手的一步是几次小的写，TCP 默认（Nagle 算法）要等第一次被确认才发第二次，每次多等一个来回。从 TCP 连上到收到 `session_ready`，客户端等服务端的次数从 4 次减到 2 次（TLS 一次，三条消息一次；`core/tests/far_path.h` 的代理每个方向拖 50 毫秒，数出来的）；`TCP_NODELAY` 省下的没有测，本机上的确认立刻就到，代理看不出来。

## 多个网络出口

画面连接用控制连接的那一对地址（3.2.1 起）：服务端把画面的 UDP 绑定在控制连接到达的本机地址上（`TlsConnection::local_ip`，经 `SessionOrigin::local_ip` 交给 `MediaHost`，装成服务时由守护进程转给 agent），客户端往控制连接实际连上的服务端地址发（`ClientConnection::peer_ip`），不再重新解析主机名。原来服务端绑在所有地址上，第一个包到了以后 `connect()` 到客户端，回包的源地址由路由表决定；被控端有多个出口（Wi-Fi 和网线、VPN、Tailscale）时，这个地址可能不是客户端发往的那个，客户端（UDP 已 connect 到原地址）收不到画面：登录成功、画面不来。绑定失败（比如带作用域的 IPv6 链路本地地址）时退回绑定所有地址。TCP 画面连接不受影响。

## TLS 与服务器身份

- 只接受 TLS 1.3。
- 服务端首次启动时生成自签证书（ECDSA P-256），保存在服务端配置目录，之后一直使用同一张证书。
- 客户端不校验证书链，而是核对**证书公钥（SubjectPublicKeyInfo）的 SHA-256 指纹**：
  - 首次连接某台主机：显示指纹，用户确认后保存（和 SSH 首次连接一样）。服务端界面或命令行能显示本机指纹，供用户比对。
  - 之后连接：指纹必须一致，不一致时直接拒绝并明确提示“服务器身份已变化”，不提供“仍然连接”的快捷按钮。
- 换证书（重装系统等）后，用户在客户端里删掉旧指纹再重新确认。
- 实现：`core/include/rdmachine/tls.h`（基于 Mbed TLS 3.6，`GenerateTlsIdentity`、`CertificateFingerprint`、`TlsListener`、`TlsConnect`）。客户端拿到指纹后先交给 `ClientOptions::trust_server` 判断，通过之前不发送任何消息。

## 分帧

控制连接上的每条消息是：

```text
[ 4 字节大端长度 N ][ N 字节 UTF-8 JSON 对象 ]
```

- N 必须在 1 到 65536 之间。收到 0 或超过 65536 的长度时，接收方直接关闭连接（协议错误，不回 `error`）。
- JSON 必须是对象，并带字符串字段 `type`。
- 实现：`core/include/rdmachine/frame.h`（`EncodeFrame`、`FrameDecoder`）。

## 消息

实现：`core/include/rdmachine/messages.h`（`SerializeMessage`、`ParseMessage`）。

通用规则：

- 不认识的字段一律忽略，方便以后加字段。
- 不认识的 `type`、缺字段、字段类型不对：接收方回 `error`（`code` 为 `bad_message`）后关闭连接。
- 二进制字段用标准 base64（RFC 4648，带填充）。
- 状态机之外的消息（比如没登录就发 `session_request`）：回 `error`（`code` 为 `unexpected`）后关闭。

### hello（客户端 → 服务端）

连接建立后客户端发的第一条消息。

| 字段 | 类型 | 说明 |
| --- | --- | --- |
| `protocol` | 整数 ≥ 0 | 基础版本，0 |
| `revision` | 整数 ≥ 0，可选 | 客户端的修订（4.0.0 起是 1；没有就是 0） |
| `client_name` | 字符串 | 客户端机器名，用于日志和以后的审批弹窗 |
| `client_version` | 字符串 | rdmachine 版本 |

### server_hello（服务端 → 客户端）

| 字段 | 类型 | 说明 |
| --- | --- | --- |
| `protocol` | 整数 | 服务端的基础版本。和客户端不一致时，服务端发完 `server_hello` 紧接着发 `error`（`incompatible`）并关闭，客户端提示升级 |
| `revision` | 整数，可选 | 服务端的修订；两边按较小的那个用 |
| `server_name` | 字符串 | 服务端机器名 |
| `server_version` | 字符串 | rdmachine 版本 |
| `client_since` | 字符串，可选 | 最近一个改了客户端的版本（7.6.2 起，`protocol.h` 的 `kClientChangedIn`）。客户端比它旧，就提醒用户更新；只改了服务端的版本不动它，不然客户端会叫人去装一样的东西 |
| `auth_methods` | 字符串数组 | 固定是 `["password"]`。6.0.0 起只有密码一种登录方式（配对码删掉了）；这一项留着是因为 6.0 以前的客户端要读它，新客户端不读 |

### auth（客户端 → 服务端）

| 字段 | 类型 | 说明 |
| --- | --- | --- |
| `method` | 字符串 | 固定是 `password`；别的值（6.0 以前的客户端可能发 `pairing_code`）服务端回 `bad_message` |
| `username` / `password` | 字符串 | 被控 Mac 上的账号和密码 |

- **账号密码**：服务端用系统认证（PAM）。有人登录时只接受那个用户的密码，在登录窗口时接受这台 Mac 上任何账号的密码（见下文“登录规则”）。
- 服务端不记录密码，日志里只写用户名和结果。

### auth_result（服务端 → 客户端）

| 字段 | 类型 | 说明 |
| --- | --- | --- |
| `ok` | 布尔 | 是否通过 |
| `error` | 字符串 | `ok` 为 false 时必有，见下文错误码 |
| `retry_after_ms` | 整数，可选 | 被限流时，多久后才能再试 |

失败后连接保持打开，客户端可以再发 `auth`。限流：同一来源 IP 1 分钟内失败 5 次后，1 分钟内的所有 `auth` 都直接回 `rate_limited`。

### session_request（客户端 → 服务端）

登录成功后发。所有字段都可省略。

| 字段 | 类型 | 默认 | 说明 |
| --- | --- | --- | --- |
| `display_index` | 整数 ≥ 0 | 0 | 采集哪块显示器，0 是主显示器（同 rdaccel 的 `display_index`） |
| `transport` | 字符串 | `udp` | 6.0.0 起客户端不发；发了也只接受 `udp`（6.0 以前的客户端在 UDP 建连超时后会用 `tcp` 再请求一次，服务端回 `bad_message`） |
| `view_only` | 布尔 | false | 只看不控：服务端丢弃这个会话的键鼠事件 |
| `text_mode` | 布尔 | false | 以文字模式开始会话，见下文“文字模式” |
| `desktop` | 对象 | 无 | 客户端要的桌面：`width`、`height`（像素，≥ 1）、`scale`（每点像素数，可省略，默认 1）。服务端按它建虚拟显示器并共享那块屏，这时 `display_index` 不起作用。见下文“请求桌面” |
| `extra_desktops` | 数组 | 无 | 扩展桌面的其余显示器（修订 2，最多 3 项，要和 `desktop` 一起）。见下文“扩展桌面” |
| `audio` | 布尔 | false | 客户端要被控 Mac 的声音（修订 3）。见下文“声音” |

### session_ready（服务端 → 客户端）

| 字段 | 类型 | 说明 |
| --- | --- | --- |
| `transport` | 字符串 | 固定是 `udp`；留着是因为 6.0 以前的客户端要读它，新客户端不读 |
| `port` | 整数 1–65535 | rdaccel 监听的端口 |
| `key` | base64，32 字节 | 本次会话的 rdaccel 密钥，每次会话重新随机生成 |
| `auth_token` | base64，32 字节 | 一次性令牌，客户端放进 rdaccel viewer 的 `auth_token`；服务端在 `on_auth` 里用常数时间比较核对，用一次就作废，30 秒内没用也作废 |
| `displays` | 数组 | 可选的显示器：`index`、`name`、`width`、`height`（像素）、`scale`（每点像素数） |
| `desktop` | 对象，可选 | 为这次请求建好的桌面（`width`、`height`、`scale`，尺寸可能被调整过）。没有这个字段：客户端没请求，或者服务端建不了，画面是服务端自己的显示器，客户端按比例缩放显示 |
| `login_window` | 布尔，可选 | `true`：画面是被控 Mac 的登录窗口（还没有人登录）。用户在那里登录后会话迁移到他的桌面，见下文“会话迁移”。没有这个字段等于 `false` |
| `extra_displays` | 数组，可选 | 为 `extra_desktops` 建好的显示器：`port`、`desktop`、`x`、`y`（修订 2）。密钥和令牌由会话的派生，见“扩展桌面” |
| `audio` | 布尔，可选 | `true`：这次会话有声音（修订 3），客户端给主画面的 viewer 打开声音。没有这个字段等于 `false` |
| `audio_reason` | 字符串，可选 | `audio` 不为 `true` 而客户端要了声音时说明原因：`disabled`（服务端设置关了）、`login_window`（登录窗口没有声音）、`unsupported`（系统或构建不支持）。没有权限不在这里说（会话中途可能授权），在会话统计里 |

客户端收到后立刻用 `rda_udp_connect(host, port)`加上 `key`、`auth_token` 创建 rdaccel viewer。`key` 和 `auth_token` 只在内存里保存，用完清零。

### ping / pong（双向）

`{"type":"ping","id":<整数>}`，对方回同样 `id` 的 `pong`。心跳（3.1.0 起加快）：客户端每 2 秒发一次 ping，4 秒没收到服务端的任何消息就在画面上显示“连接中断”，12 秒就认为断开并自动重连；服务端 5 秒没收到消息就发 ping，15 秒收不到任何消息就断开。会话迁移期间服务端可能正在新的地方建桌面，半分钟不说话，客户端这时和连接时一样等 35 秒（`ClientOptions::session_timeout_ms`），也不显示“连接中断”（7.6.0；以前照旧是 4 秒和 12 秒）。画面连接的保活由 rdaccel 自己负责。

### bye（双向）

`{"type":"bye","reason":"<原因>"}`，发完关闭。原因：`user_closed`（用户主动断开）、`server_shutdown`、`session_replaced`（另一个客户端登录后接管了会话，见下文“接管”）、`idle_timeout`、`console_changed`（被控 Mac 上换了另一个人登录，见“会话迁移”）、`server_disconnected`（被控端菜单里点了“断开当前连接”，客户端不自动重连）；客户端自己发现连接断了时是 `connection_lost` 或 `media_lost`（7.4.0；网络恢复得快，这条 `bye` 还能送到，见“断线后接着用”）；登录成功而画面连接没建起来也是 `media_lost`，等不到 `session_ready` 是 `connection_lost`（7.6.0；以前都说 `user_closed`）。服务端停止时先发 `bye`（`server_shutdown`）再关连接，客户端据此自动重连。

### 接管

会话进行中又有一个客户端登录并发 `session_request`：服务端给旧连接发 `bye`（`session_replaced`）并关闭，等它的会话结束（最多 10 秒），再为新连接开始会话；新连接不会收到 `busy`。旧连接自己也还在等会话开始时（agent 没有回答），它不再等下去，回 `error`（`unavailable`），由新连接接着等（7.6.0）。自用场景下，这多半是同一个人换了一台电脑连。旧会话的桌面留给新连接用（见“断线后接着用”）。

### 断线后接着用

7.4.0。网络断 10 秒以上，会话就结束了，客户端随后自动重连。以前虚拟屏跟着会话拆掉、重连时再建，窗口被系统挪到真实显示器上再挪回来，位置和大小都可能变。现在服务端把断线会话的桌面留 2 分钟（`MediaHostOptions::keep_desktop`），客户端回来就用原来那块，窗口都在原处。

- **怎么算断线**（`SessionEnd::kCutOff`）：控制连接没有 `bye` 就没了；15 秒没有消息（`idle_timeout`）；被新连接接管；客户端的 `bye` 是 `connection_lost` 或 `media_lost`，包括重连时登录成功、画面却没连上的那次（7.6.0；以前它说 `user_closed`，留着的桌面就被拆了）。用户关窗口（`user_closed`）、被控端点了断开、会话迁移、出错都算结束，桌面马上拆。7.3 及更早的客户端断线后也说 `user_closed`：网络在 15 秒之内恢复、这条 `bye` 送到了，桌面就留不住；断得更久没有影响。
- **回来时**：桌面还是主显示器、尺寸和请求的一样就直接用；尺寸不同就原地改；改不了或者已经不是主显示器，就拆掉重建。这次请求没有 `desktop` 时先拆掉。画面从头发一遍（新的会话、新的密钥），这一点和以前一样。
- **没回来**：2 分钟后拆掉，真实显示器恢复原样。等待期间显示器不休眠。被控端菜单里可以提前恢复（“不等了，恢复这台 Mac 的屏幕”）。
- **扩展桌面**的其他显示器不留，回来时重建，上面的窗口会挪到主桌面。
- **装成服务时**：守护进程在 `end_session` 里带 `keep_desktop: true`，桌面留在那个 agent 里；下一次会话要在另一个 agent 上开始（比如这期间退出了登录）时，先发 `release_desktop`，等它拆完再开始。agent 30 秒还没开始好的会话，守护进程也这样收回：客户端马上会再来。
- **客户端**自动重连的时间也是 2 分钟（`kReconnectFor`，以前 1 分钟）。

实现：`session/src/kept_desktop.cpp`（`KeptDesktop`）、`MediaHost::StartSession` / `EndSession`、`core/src/server_session.cpp`。测试：`session/tests/test_kept_desktop.cpp`、`core/tests/test_control.cpp`、`test_server_session.cpp`、`session/tests/test_media_e2e.cpp` 和 `test_daemon_e2e.cpp`（`ADroppedClientFindsItsDesktopAgain` 等）。

### session_moving（服务端 → 客户端）

`{"type":"session_moving","reason":"<原因>"}`，会话进行中才发：画面要换到被控 Mac 的另一个图形会话（有人在登录窗口登录、退出登录、切换用户）。旧的 rdaccel 连接随后断开，控制连接保持；之后同一条连接上会再来一条 `session_ready`（新的端口、密钥、令牌，`login_window` 表示新画面是不是登录窗口），客户端用它建新的画面连接，也可能是 `bye` / `error`（迁移失败）。原因：`user_logged_in`、`user_logged_out`、`user_switched`、`agent_restarted`、`server_stopping`（这个会话的服务端被主动退出或停止：5 秒内回来就接着迁移过去，比如 `rdmachine-service restart`；不回来就发 `bye`（`server_shutdown`））。见下文“会话迁移”。

### error（双向）

`{"type":"error","code":"<错误码>","message":"<给人看的说明，可选>"}`，发完关闭连接。

## 请求桌面

要解决的问题：HiDPI 是被控端显示模式的属性。被控端是 1 倍的屏（没接显示器、普通外接屏、虚拟机）时，画面拉到 Retina 客户端上要么字很小、要么放大后发虚；像素数或宽高比和客户端窗口不一致时还要经过非整数倍缩放、留黑边。客户端怎么缩放都补不回来。

做法：客户端只说自己要什么样的桌面，服务端去建。

- **规格**（`DesktopSpec`）：`width`、`height` 是像素，`scale` 是每点像素数。Retina 屏上 1440 × 900 点的窗口请求 `{"width":2880,"height":1800,"scale":2}`。
- **服务端怎么取整**（`PlanDesktop`）：`scale` 归到 1 或 2（macOS 只有这两种；≥ 1.5 算 2），像素尽量原样保留（一个像素对一个像素比“一个点多大”重要）；宽高取偶数（点数是整数，视频编码也要偶数）；每边至少 320 点，最大 7680 × 4320 像素。尺寸或 `scale` 不是正数的请求当作没有请求。
- **建屏**（macOS，`CGVirtualDisplay`）：一块名为“RDMachine Desktop”的虚拟显示器，只有一个模式，就是请求的点数和像素数；它成为主显示器（rdaccel 的 0 号屏），真实显示器全部镜像它，所以所有窗口都在这块屏上，被控端屏幕上看到的是同一个桌面。没有显示器的 Mac 上它就是唯一的屏。
- **会话开始时**：`session_request.desktop`。建好后 `session_ready.desktop` 回实际规格，画面流的尺寸就是它的像素数。
- **窗口变化时**：客户端发 rdaccel 应用消息，类型 `0x10003`（`RDA_MSG_USER_FIRST + 3`，`kDesktopRequestMessageType`），客户端到服务端，内容是 JSON `{"width":2048,"height":1536,"scale":2}`。服务端停采集、原地改虚拟屏的模式（显示器不变）、重新开始采集，客户端收到新尺寸的画面流（rdaccel 的 `on_stream_info`）；没有单独的应答。采集没能重新开始时（系统一时没列出这块显示器），和被系统停掉时一样每 2 秒再试，直到成功（`CaptureKeeper`；7.6.0 以前只记一行日志，画面就停在那里）；几块显示器各试各的，不碰正常的那些。连续几条只处理最新的一条；取整后和现在一样的不处理；会话开始时没建桌面的，这条消息忽略。Mac 客户端在拖动结束、进出全屏、窗口换到缩放不同的屏幕之后 0.25 秒发送，拖动过程中不发。
- **结束时**：会话结束（包括服务端进程退出或崩溃：虚拟屏随进程消失）后，真实显示器取消镜像，回到原来的位置和分辨率。断线的会话除外：桌面先留 2 分钟（见“断线后接着用”）。
- **建不了时**：系统没有 `CGVirtualDisplay`、创建失败：服务端照常开始会话，共享 `display_index` 指的那块真实显示器，`session_ready` 里没有 `desktop`，客户端按比例缩放显示（窗口保持服务端屏幕的宽高比）。不回错误。
- **键鼠**：坐标仍然是画面流里的像素。rdaccel 的注入器每次换算时读显示器当前的模式，桌面改过大小之后不用重建。
- **缩放模式的客户端屏幕**（MacBook Air 等默认“看起来像 1470 × 956”、面板却不是它的 2 倍）：客户端按窗口的后备像素（点数 × 2）请求，画面和窗口的后备存储一个像素对一个像素，再由 macOS 把整屏缩到面板上，和本机任何窗口的显示方式一样。按面板的物理像素请求反而更糊：画面要先放大到后备存储、再被系统缩小，经过两次重采样。窗口模式下应用绕不开系统的这次缩放。
- 控制协议只加了可选字段，版本仍是 0；旧服务端忽略 `desktop`，旧客户端不发。

注意：进程只有通过 AppKit 的事件循环才能得知新显示器的模式，所以 macOS 上服务端的主线程总是跑 `NSApplication`（`--headless` 也是，只是不显示任何界面）。

实现：`core/include/rdmachine/desktop.h`（规格、取整、消息）；`session/include/rdmachine/session/virtual_desktop.h`（`VirtualDesktop`，macOS 实现在 `session/src/virtual_desktop_mac.mm`）；服务端在 `MediaHost`（`StartSession` 里建，`DesktopLoop` 处理中途的请求）；Mac 客户端在 `client/app_delegate.mm`（`initialDesktop`）和 `client/remote_window.mm`（`requestDesktop`）；命令行客户端 `rdmachine-connect --desktop=2880x1800@2 --resize-desktop=2048x1536@2`。测试：`core/tests/test_desktop.cpp`、`session/tests/test_media_e2e.cpp`（用记录调用的假桌面）、`session/tests/test_virtual_desktop_mac.mm` 和 `tools/smoke_test.sh`（真的虚拟屏，会让本机屏幕重排几秒，要 `RDM_TEST_VIRTUAL_DESKTOP=1`）。

## 扩展桌面

修订 2（4.0.0）。客户端全屏、这台 Mac 有不止一块屏幕、“显示 → 全屏时使用所有显示器”开着（默认）时，`session_request` 除了 `desktop` 再带 `extra_desktops`：其余每块屏幕一项（最多 3 项），`{"desktop":{"width":1920,"height":1080,"scale":1},"x":1440,"y":0}`，`x`、`y` 是这块屏幕的左上角相对于主屏幕左上角的位置（点，y 向下），按客户端屏幕的排列。

服务端（macOS）先照常建主桌面（真实显示器镜像它），再为每项建一块虚拟显示器（“RDMachine Desktop 2”起），放在那个位置、不镜像，成为扩展桌面；系统可能把它挪到和别的显示器挨着，实际位置按 rdaccel 的显示器列表认出它是第几块。每块显示器一个 rdaccel host、一条画面连接，端口是画面端口加 2 加序号（4102、4103、4104；UDP 或 TCP 跟主画面一样），各有自己的键鼠注入（坐标是那块显示器自己的）。密钥和令牌不另外传：由会话的密钥派生（HMAC-SHA256，标签 `rdmachine extra display key <序号>` 和 `rdmachine extra display token <序号>`，令牌的输入还带上会话令牌），两边各算各的；每条连接的密钥都不同（同一把密钥用在两条连接上会重用 nonce）。`session_ready` 里 `extra_displays` 列出建好的：`{"port":4102,"desktop":{...},"x":1440,"y":0}`；建不了的不列，旧服务端不认识 `extra_desktops`，什么都不列，客户端照旧一块屏。

客户端在每块对应的屏幕上开一个无边框、盖住菜单栏的窗口，连上那块显示器的画面；鼠标移到哪块屏幕，输入就走哪条连接，服务端的指针跟着进那块显示器；键盘走当时的前台窗口，进的是同一个系统。剪贴板、统计和输入法同步只走主画面。切到别的应用时这些窗口隐藏。显示器在会话开始时建好，中途不变：进出全屏或改了设置，客户端用保存的登录重新连接一次（“正在切换显示器”）；会话迁移时客户端按新的 `session_ready` 重新连上各块。

会话期间服务端不让显示器因空闲睡眠（`PreventUserIdleDisplaySleep`，4.0.0），连接时还会唤醒睡着的显示器：显示器一睡截屏就停，画面停住直到远程那边点一下或按一下键。

## 文字模式

省流量用（按流量计费的链路）：体验和普通模式一样，流量更少。先保证体验，再在看不出来的地方省。静止的、以及正在打字的文字和界面减到每块 16 色（不够像时 32 或 64 色；只在边缘上有误差，平滑的地方不动）、用专门的编码立刻发出，这部分省 3–7 倍。画面在动的时候（滚动、进出全屏、影片）照普通模式整体走视频，停下后把文字无损补上；视频和码率跟普通模式完全一样（没有单独的视频额度）。滚动和拖窗省三到六成，影片和进出全屏基本不省。数字见 rdaccel 的 CHANGELOG 1.9.1。运动后留在画面上的杂色（白底上的浅色线和带、壁纸和图标边上的彩色细线）在 rdaccel 1.9.3（rdmachine 3.2.4）修掉了，原因见它的 CHANGELOG。rdaccel 1.9.4（rdmachine 3.2.6）起，滚动停下后只重发运动时先走了视频的部分，不再把整页文字重发、把照片重新打磨一遍（模拟里慢速滚动的流量少两到三成，快速滚动少百分之几，画质不变）。rdaccel 1.9.6（rdmachine 3.2.8）起，窗口移动时边上剩下的碎边角合成一块发：在真实录屏上拖窗口少 59%、滚动少 38%，此前拖窗口比普通模式还多 69%。

- **谁决定**：客户端（它知道自己的链路要不要省）。默认关：不在乎流量时普通模式画质更好（照片、视频、动画）。
- **会话开始时**：`session_request.text_mode`（可省略，默认 false）。
- **会话中途**：rdaccel 应用消息，类型 `0x10004`（`RDA_MSG_USER_FIRST + 4`，`kPictureModeMessageType`），客户端到服务端，内容是 JSON `{"text_mode":true}`。服务端调用 `rda_host_set_text_mode`，下一帧生效；没有单独的应答。关掉时服务端整屏刷新一次（换回原色）。不认识的字段忽略，以后的画面模式加在这个对象里。
- **客户端知道当前状态**：会话统计（见下）里的 `text_mode`；Mac 客户端的浮窗打开时多显示一行 “Data saver”。
- **桌面的分辨率**：文字模式下 Mac 客户端默认请求 1 倍的桌面（“请求桌面”的 `scale` 为 1，像素数 = 窗口的点数），即使窗口在 Retina 屏上：要发的像素是 2 倍桌面的四分之一。被控端按 1 倍渲染文字，客户端在画面正好按 2 倍显示时在 GPU 上放大（默认用按 macOS 文字训练的小模型，见[1 倍画面放大](upscaler.md)；7.2 以前是每个像素变成 2 × 2 的最近邻）。切换文字模式时客户端重新请求桌面（开：1 倍；关：回到窗口的缩放系数）。菜单 View → Data Saver at Standard Resolution (1x) 可以关掉，默认开。服务端不需要知道这件事。
- Mac 客户端：菜单 View → Data Saver (Sharp Text)，选择会记住，下次连接直接用。命令行客户端：`rdmachine-connect --text-mode`（开始时），`--set-text-mode=on|off`（收到画面后切换）。
- 控制协议只加了可选字段，版本仍是 0；旧服务端忽略 `text_mode` 和这条消息（画面照常，只是不省），旧客户端不发。

实现：`core/include/rdmachine/picture_mode.h`（消息）；服务端在 `MediaHost`（`StartSession`、`OnMessage`）；Mac 客户端在 `client/app_delegate.mm`（`toggleTextMode:`）和 `client/remote_window.mm`（`sendPictureMode`）。测试：`core/tests/test_picture_mode.cpp`、`test_messages.cpp`、`session/tests/test_media_e2e.cpp`（`TextModeIsAskedForAtTheStartAndChangedWhileRunning`）。

## 看不见时不发画面

7.4.0。客户端的窗口谁也看不见时，服务端不编码也不发画面；声音、剪贴板、文件和统计照旧。

- **消息**：rdaccel 应用消息，类型 `0x10016`（`RDA_MSG_USER_FIRST + 0x16`，`kPictureControlMessageType`），客户端到服务端，JSON `{"paused":true}`。服务端调用 `rda_host_set_picture_paused`。没有应答；不认识的字段忽略，看不懂就当作没有暂停。会话开始时是没有暂停；会话迁移后客户端再说一次。旧服务端忽略这条消息（照发），旧客户端不发。
- **说的是哪块画面**：收到它的那条画面连接。扩展桌面的每块显示器有自己的窗口，各停各的。
- **Mac 客户端怎么判断**：macOS 的窗口遮挡状态（`NSWindow.occlusionState`：最小化、在别的桌面、被完全盖住、本机锁屏），加上本机屏幕睡眠的通知。看不见满 2 秒才说（来回切桌面、看一眼调度中心不受影响），看得见时马上说；在窗口里动了鼠标或键盘，也当作看得见。
- **恢复时**：采集一直开着，最新的一帧留在服务端；恢复后 25 毫秒内发出这期间变了的部分。看到新画面要一个来回加上发送的时间，这之前是离开时的样子。
- 服务端日志：`picture paused (the client's window is hidden)`、`picture resumed after N s`。

实现：`core/include/rdmachine/picture_mode.h`（消息）；服务端在 `MediaHost::OnMessage`、`OnExtraMessage`；客户端在 `RemoteSession::SetPicturePaused` 和 `client/remote_window.mm`（`checkPictureSeen`）。测试：`core/tests/test_picture_mode.cpp`、`client/tests/test_window_input.mm`、`session/tests/test_media_e2e.cpp`（`NothingIsSentWhileTheClientsWindowIsHidden`），rdaccel 的 `PublicApi.NothingIsSentWhileNobodySeesThePicture`。

## 声音

修订 3（5.0.0），设计和取舍见[声音](audio.md)。被控 Mac 的系统声音（Process Tap）用 Opus 编码，走 rdaccel 的数据报（不重传、排在画面前、加密），只有 UDP 上有；TCP 上没有声音。

- **会话开始时**：客户端在 `session_request` 里带 `audio: true`（Mac 客户端：菜单 声音 → 播放远程电脑的声音，默认开；命令行客户端：`--audio`，永远用空设备）。服务端设置“把这台 Mac 的声音传给客户端”开着、不是登录窗口时开始传，`session_ready.audio` 为 `true`；否则 `false` 加 `audio_reason`。客户端只给主画面的 viewer 打开声音（rdaccel 的 `rda_viewer_config.audio`），扩展桌面的其余画面没有。rdaccel 在 viewer 连上、握手里说了要声音时才开始采集（本机静音也从那时起），viewer 走了就停。
- **只在修订 ≥ 3 时用**：服务端在协商出的修订不够时把 `session_request.audio` 当成 false，回复里也不带这两个字段；旧服务端忽略这个字段、不回 `audio`，客户端就不开声音；旧客户端不发，服务端不采集。两个方向都照常工作，只是没有声音。
- **会话中途**：rdaccel 应用消息，类型 `0x10013`（`RDA_MSG_USER_FIRST + 0x13`，`kAudioControlMessageType`），客户端到服务端，JSON `{"paused":false}`。`paused` 为真：用户在菜单里关了声音，或者客户端的默认输出静了音、音量为 0（没人听得到）。服务端调用 `rda_host_set_audio_paused`，不编码也不发；本机照旧静音。恢复时当成新的一段声音。不认识的字段忽略。会话迁移后客户端把暂停状态再发一次。
- **档位**不单独传：服务端在会话开始时和每次收到文字模式消息时，`text_mode` 为真就用省流量的档位（20 ms 一帧、立体声 96 kbps），否则普通档位（10 ms、160 kbps）。
- **本机静音**：服务端设置“传声音时这台 Mac 自己不出声”（默认开），只在声音真的在往客户端传的会话里，且确认有“系统声音录制”权限之后；客户端暂停期间照旧静音。
- **守护进程**：`start_session.request` 原样带着 `audio`，`grant` 带回 `audio` / `audio_reason`；守护进程和 agent 之间没有新消息。

实现：`core/include/rdmachine/audio_control.h`（消息）；服务端在 `MediaHost`（`StartSession`、`OnMessage`、`StatsLoop`、`EndSession`）；客户端在 `RemoteSession`（`Options::audio`、`SetAudioPaused`，播放器跟着 viewer 建和拆）和 `client/app_delegate.mm`（`togglePlaySound:`）和 `client/remote_window.mm`（浮窗的“声音”一项）。测试：`core/tests/test_audio_control.cpp`、`test_messages.cpp`、`test_server_session.cpp`（`SoundOnlyFromRevision3`）、`session/tests/test_media_e2e.cpp`（`MediaE2EAudio.*`）、`test_daemon_e2e.cpp`（`SoundGoesThroughTheDaemonAndFollowsTheMove`）、`tools/smoke_test.sh`。

## 麦克风

7.7.0，设计和取舍见[麦克风](microphone.md)。客户端这台 Mac 的麦克风，给被控 Mac 上的应用用：那边多一个“RDMachine 麦克风”。语音走 rdaccel 的数据报（`rda_viewer_submit_voice`，3.11.0），这里只有两条消息，都是 rdaccel 应用消息、JSON，走主画面的连接。

- **`0x10019` 给不给**（`RDA_MSG_USER_FIRST + 0x19`，`kMicrophoneOfferMessageType`），客户端到服务端：`{"on":true}`；用不了时带原因 `{"on":true,"problem":"no_permission"}`（或 `no_device`、`failed`；`not_taken` 是客户端收到了声音，但画面连接不收）。菜单 声音 → 让远程电脑使用这台 Mac 的麦克风，默认关；关着就不发。每条新的画面连接重新说一次，变了再说。
- **`0x1001A` 现在怎么样**（`RDA_MSG_USER_FIRST + 0x1A`，`kMicrophoneStateMessageType`），服务端到客户端：`{"state":"recording"}`。画面连上时说一次，之后变了才说。

| `state` | 意思 | 客户端做什么 |
| --- | --- | --- |
| `no_driver` | 驱动没装，或系统没有加载它 | 浮窗说明 |
| `off` | 服务端设置关了，或这次会话只看不控 | 浮窗说明 |
| `login_window` | 在登录窗口 | 等桌面 |
| `available` | 可以用，客户端还没有给 | |
| `ready` | 麦克风在了，没有应用在录 | 麦克风关着 |
| `recording` | 有应用在录 | 打开麦克风，开始发 |

- **按需打开**：只有收到 `recording`、用户打开了这一项并且有权限时，客户端才打开麦克风；别的状态（包括不认识的）都关着。应用停下 1 秒后服务端才说 `ready`：换个设置常常是关了马上再开。
- **断线**：服务端把麦克风和桌面一起留 2 分钟，送静音。接上后 5 秒内客户端没有说 `on`，就拿掉。
- **新旧版本**：旧服务端不发 `0x1001A`，客户端就知道它没有；旧客户端不发 `0x10019`，服务端不启动任何东西。协议修订不变。
- **关掉以后**，客户端把这一次的数字放在 `0x10018` 的 `microphone` 里报一次（见“客户端的情况”）。

实现：`core/include/rdmachine/microphone_wire.h`（消息和浮窗的那一行）；服务端 `VirtualMicrophone`（`session/`）和 `MediaHost`；客户端 `RemoteSession`（`SetMicrophone`）、`SharedMicrophone`（`session/`）、`client/app_delegate.mm`（`toggleShareMicrophone:`）、`client/remote_window.mm`。测试：`core/tests/test_microphone_wire.cpp`、`session/tests/test_virtual_microphone.cpp`、`test_remote_session.cpp`、`test_media_e2e.cpp`（`MediaE2EMicrophone.*`）。

## 守护进程和 agent

装成服务（`rdmachine-service install`）以后，被控 Mac 上的服务端分成三份同一个程序（`RDMachine Server.app` 里的 `rdmachine-server`）：

- **守护进程**（`--daemon`，LaunchDaemon，root，开机就运行）：监听 TCP 4100，持有服务端身份（`/Library/Application Support/rdmachine`，安装时从用户的配置目录复制过来，客户端看到的指纹不变），负责登录（PAM）和配对码，按“谁占着控制台”把会话交给对应的 agent。
- **登录窗口 agent**（`--login-window`，登录窗口会话里的 LaunchAgent，root）：没人登录时的画面。
- **用户 agent**（菜单栏应用，用户会话里的 LaunchAgent）：那个用户的桌面；守护进程的套接字存在时自动成为 agent，否则像 3.0 之前那样自己监听（独立模式）。

agent 负责画面：rdaccel 的采集、编码、注入和虚拟屏，画面的 UDP 4100 由正在服务的那个 agent 自己监听（同一时刻只有一个）。守护进程和 agent 之间是本机的 Unix 套接字 `/var/run/rdmachine/agent.sock`，帧格式同控制协议（4 字节长度 + JSON），不加密；守护进程只接受代码签名和自己相同的程序（用对方的 audit token 核对指定要求），登录窗口 agent 必须是 root，用户 agent 是那个用户。消息（`core/include/rdmachine/agent_link.h`）：

| 方向 | 消息 | 内容 |
| --- | --- | --- |
| agent → 守护进程 | `hello` | `kind`（`aqua` / `loginwindow`）、`version`（1） |
| 守护进程 → agent | `welcome` | 服务端名、指纹、端口（给菜单栏显示） |
| 守护进程 → agent | `start_session` | `id`、`request`（同 `session_request`）、`secrets`（密钥和令牌）、`origin`、可选 `login`（账号密码，见下文） |
| agent → 守护进程 | `session_started` / `session_failed` | `reply_to`；`grant`（同 `session_ready`，不含密钥）或 `error` |
| 守护进程 → agent | `end_session` | `id`、可选 `keep_desktop`（断线：桌面先留着）；agent 停掉画面、放开端口后回 `session_ended` |
| 守护进程 → agent | `release_desktop` | `id`；agent 拆掉留着的桌面后回 `desktop_released` |
| agent → 守护进程 | `disconnect` / `settings` | 菜单里的“断开当前连接”；端口改了（守护进程换端口重新监听）。只接受当前控制台用户的 agent |

**agent 卡死**（7.6.0）：agent 用一个线程按顺序处理收到的消息，卡在哪一条上（2026-12-31 出现过：结束会话时关套接字死锁），后面的就都没有回答了，以前这台 Mac 从此连不上，直到有人在它上面重启服务。现在守护进程记着每个 agent 还欠哪些回答，从它着手处理那一条起，超过那一条的时限（`start_session` 30 秒，`end_session`、`release_desktop` 5 秒，过了就没有人再等）又过了 15 秒，就认定它卡死了：在日志里写下它卡在什么上，断开它，给套接字那一头的进程（系统说的 pid，不是 agent 自己报的）发 SIGKILL，launchd 会把它重新拉起来。只是慢的 agent 不会被杀：结束一次会话平时要 2 到 4 秒，建桌面最多 30 秒；前面还有没做完的事不算在后一条的时间里，Mac 睡眠的时间也不算。这期间连进来的客户端不会被拒绝，新的 agent 一连上来就把会话交给它（总共还是最多 30 秒）。实现：`Daemon::EndIfHung`、`AgentForStart`；测试：`session/tests/test_daemon.cpp`（假的 agent）。

**登录规则**：有人登录时只接受那个用户的密码（`not_console_user`）；在登录窗口时接受这台 Mac 上任何账号的密码。守护进程找不到该接手的 agent 时（登录窗口或用户会话的 agent 还没起来）`session_request` 回 `error`（`unavailable`）。

**替用户填写密码**：用账号密码登录后的第一个会话，如果在登录窗口或者用户会话正锁着屏，agent 等画面连上后轻按 Shift 唤醒显示器，1.5 秒后把密码填进去并回车（登录窗口设成“姓名和密码”时先填账号和 Tab）。ASCII 按美式键盘的物理键发，其他字符按字符发。密码只在守护进程和 agent 的内存里留到这次会话开始，填完清零，不写盘、不进日志；配对码登录不填。会话迁移到登录窗口（用户退出登录）时不填，免得刚退出又被登录回去。

## 会话迁移

控制台换了主人时，守护进程在控制连接上把会话搬过去，客户端不用重新登录：

1. 守护进程每 250 毫秒看一次控制台（`/dev/console` 的主人）和正在服务的 agent。主人变了，或者那个 agent 没了（崩溃后 launchd 重启它）：
   - 新主人是登录窗口，或者就是这次登录的账号：发 `session_moving`，下一轮结束旧 agent 的画面（等它放开端口），然后每秒尝试在新 agent 上开始，最多 60 秒；成功就发新的 `session_ready`，失败发 `error`。
   - 新主人是别人：发 `bye`（`console_changed`），结束会话。
2. 客户端收到 `session_moving` 后不把画面断开当成失败，等新的 `session_ready`（最多 75 秒），再建新的画面连接，把窗口大小（请求桌面）、键盘语言、文字模式重新告诉服务端。属于一条画面连接的东西（viewer、播放器、剪贴板同步、扩展桌面的其余画面、告诉过服务端的暂停）都在一个对象里（`RemoteSession::Picture`），第一条和迁移后的用同一段代码建；旧的在收到 `session_moving` 时就整个拆掉，新的 agent 不知道跟旧的说过什么，从头说起（7.6.0；以前剪贴板同步是整个会话共用一个，只对第一个 agent 说过 hello，迁移后新的 agent 就把客户端当成 2.2.0 以前的：图片、富文本和文件都粘贴不了，纯文本一复制就发过来）。应用先得到迁移的通知（`on_moved`），新服务端的消息在它后面按顺序交给应用；会话刚开始时也一样，应用说它拿到了会话（`DeliverMessages`）之前，消息都留着。
3. 画面断开和原因（`bye`、`session_moving`）可能前后脚到：客户端在画面断开后等 1.5 秒，没有收到原因才算 `media_lost`。

例子：从登录窗口连进来、输密码登录，服务端填好密码，用户会话起来后画面自动换成桌面；在远程退出登录，画面回到登录窗口（不会自动再登录）。

## 剪贴板

在一边复制的文本、富文本（RTF、HTML）、图片（PNG），可以在另一边粘贴。**内容只有在对方真正粘贴时才离开本机**：复制时只告诉对方有哪些格式，对方的应用粘贴时才来取，而且只取它要的那一种格式。在访达里复制的文件和文件夹也一样（3.3.0），见下面的“文件”。

剪贴板不走控制连接，而是走画面连接上 rdaccel 的应用消息：可靠、有序、加密，和画面分开走。控制协议因此没有新消息，版本仍是 0。

### 消息（剪贴板版本 6）

| 类型 | 方向 | 内容 |
| --- | --- | --- |
| `0x10005` hello（`RDA_MSG_USER_FIRST + 5`） | 双向，最先发 | JSON `{"version":6,"current":3}`（版本 6）：以前的连接上最后宣布过的那份，还在这边剪贴板上就叫 `current`，换了别的就叫 `gone`；没有宣布过，或者程序重新启动过、不记得了，两样都不带 |
| `0x1000A` announce | 复制的一方 | JSON `{"id":3,"formats":["text/plain","image/png"]}`：复制了哪些格式，没有内容 |
| `0x1000B` request | 粘贴的一方 | JSON `{"announce":3,"id":1,"format":"text/plain"}`：有应用在粘贴，要这一种格式 |
| `0x10006` offer | 复制的一方 | JSON，回答一个 request：`{"id":4,"request":1,"format":"text/plain","size":12}`；给不了时 `{"id":4,"request":1,"skipped":"gone"}`（`gone`：对方已经又复制了别的；`too_large`：超过上限） |
| `0x10007` data | 复制的一方 | 二进制：`id`（8 字节）、`offset`（8），小端，后面是数据。每条最多 128 KiB |
| `0x10008` ack | 粘贴的一方 | 二进制：`id`（8）、已收到的字节数（8）。版本 6：`id` 是 announce 的、字节数是 0，表示宣布收到了（旧版本对端不认识这个 `id`，忽略） |
| `0x10009` cancel | 双向 | JSON `{"id":7,"from_sender":true,"reason":"superseded"}`；`from_sender` 说明 `id` 是哪一方的编号 |
| `0x10017` packed（版本 6） | 双向 | 里面那条消息的类型（4 字节，小端），后面是它的内容，一个 Zstandard 帧（帧头里记着原始大小，最多 64 MB）；只用于 1 KB 以上的 announce 和 list |
| `1` 纯文本（`RDA_MSG_CLIPBOARD_TEXT`） | 双向 | UTF-8 文本，不带结尾的 NUL。只和没说过 hello 3 的旧版本对端用 |

格式用 MIME 名：`text/plain`（UTF-8）、`text/rtf`、`text/html`（UTF-8）、`image/png`。不认识的格式不宣布；收到不认识的忽略。一种格式最大 64 MiB，两端都查。

### 规则（两端相同）

- **复制时只宣布**：各自轮询本机剪贴板（macOS 的 `NSPasteboard.changeCount`，每 250 毫秒一次），变了就发 announce，内容看起来一样也发（同一个路径上的文件可能已经变了，7.6.0）。连接之前就在剪贴板里的内容不宣布，只宣布连接之后复制的；断线重连和会话迁移不算新的连接，见下一条。
- **断线、迁移后接着用**（7.6.0）：剪贴板比连接活得久，所以“跟这个对端说到哪里了”记在剪贴板对象上（`Clipboard::Left`：最后一份说清楚了的内容、宣布过的那份和它的编号、听对方说过的那份），下一条连接的 `ClipboardSync` 从那里接着说，客户端和服务端都一样，会话不用转交什么。
  - 断线前宣布过、还在剪贴板上的：hello 里带 `current`；对方剪贴板上还是这份的承诺，就重新放一次，又能粘贴了，隔多久都行。这边已经换了别的（带的是 `gone`，或者 `current` 是另一份），对方就把旧的拿掉，免得粘贴出旧的。两样都没带（这边的程序重新启动过）就不动：粘贴过的还能再粘贴。
  - 对方还没听说的：断线那几秒里宣布、没有收到 ack 的，断线期间或迁移期间复制的，在登录窗口时复制的（登录窗口不共享剪贴板）。上一条连接结束后 150 秒内接上的，照新复制的一样宣布；没收到 ack 的用原来的编号，对方已经有了就只回 ack。更久以后接上的算新的连接，不宣布。
  - 迁移到的 agent 是另一个进程时，它没有这边以前那份的承诺，已经说清楚了的不再说。
- **粘贴时才取**：收到 announce 的一方在本机剪贴板上放一个“承诺”（macOS：`NSPasteboardItem` 的延迟提供数据，有这些格式但没有数据）。有应用粘贴时，系统向我们要数据，我们发 request，等对方的 offer 和数据到齐后交给系统。等待期间主线程的事件循环照常转（远程窗口照常刷新），没有进展 30 秒就放弃。同一份取过的内容再粘贴时不再取。只读取 TIFF 的应用从 PNG 转。
- **只收要的**：只接受回答自己 request 的 offer，不请自来的一律 cancel（`refused`）。粘贴纯文本不会把同时复制的图片也传过来。
- **不回传**：承诺被填上数据不算新的复制（changeCount 不变）；自己的承诺从不读、不宣布，所以两端不会来回弹。
- **新的覆盖旧的**：对方又复制了别的，旧承诺作废（正在等的粘贴得到空），正在传的 cancel 掉。粘贴的一方本机复制了别的，对方的承诺同样作废。会话结束时承诺都作废：断开后粘贴马上得到空，不让应用等。两边同时复制时宣布会在路上错过，两台的剪贴板就换了一下，都还能粘贴（7.6.0；以前两边都得到空）。
- **不宣布**：空内容、密码管理器标记为 `org.nspasteboard.ConcealedType` 或 `org.nspasteboard.TransientType` 的内容。复制的是文件时只有文件名（访达还会放图标，不要）。
- **方向**：每端可以设 `both`（默认）、`send`（只从本机发给对方）、`receive`（只收对方的）或 `off`，和 NoMachine 的四档对应。不收的一方不放承诺、不取；不发的一方不宣布，request 一律回 `gone`。服务端：`rdmachine-server --clipboard=…`；命令行客户端：`rdmachine-connect --clipboard=…`；Mac 客户端暂时固定 `both`，设置项等偏好设置窗口一起做。
- **只看不控**：`view_only` 的会话（客户端请求或服务端 `--view-only`）里，服务端不接收客户端的剪贴板，只把自己的发出去。不想让对方拿到被控端剪贴板时用 `--clipboard=receive` 或 `off`。
- **旧版本**：各自连通后先发 hello。对端 1.5 秒内没说 hello 3（不说，或者说更早的版本，包括 2.0.0 和 2.1.0）就当它是旧版本：它没法在粘贴时来取，所以**服务端**一复制就把纯文本发给它（类型 1，和以前一样），**客户端**什么都不发给旧服务端。收到对端的纯文本照收。
- **命令行客户端**没有事件循环来回答系统的请求，所以收到 announce 就把所有格式取过来直接写进剪贴板（`fetch_on_announce`）。

### 节奏

rdaccel 发送时应用消息排在画面前面，所以只有短的走那里：各种小消息，和不超过 64 KB 的内容（一段文字马上就到，不管有没有文件在传）。更大的图片、长文字，还有文件和目录清单，走 rdaccel 的批量通道（`rda_*_send_bulk_message`）：排在画面后面，速度由 rdaccel 的拥塞控制决定（7.6.0；以前图片和长文字走消息通道，自己按 ack 的快慢猜速度，`transfer_pacer.h`，已删）。一个 offer 和它的 data 走同一个通道，先后不乱。

交给批量通道的收不回来，所以两边都只交出它大约 0.1 秒发得完的量（64 KB 到 1 MB，按 `rda_*_bulk_queued_bytes` 排空的快慢算，`core/include/rdmachine/bulk_gate.h`），每 10 毫秒补一次：取消一次粘贴，路上马上就空了，慢的链路上也是。图片和文件用同一个闸，应用在等的图片、文字排在文件前面。没有 ack 的，图片最多 16 MB，文件最多 32 MB（旧版本的接收方最多攒 64 MB）。对端说不出排队量时，用没有 ack 的量代替。

实现：`core/include/rdmachine/clipboard_sync.h`（`ClipboardSync`：轮询、宣布、承诺、按请求发送和接收，不依赖系统，用内存剪贴板测试；`ClipboardPromise` 是放在剪贴板上的承诺）、`clipboard_wire.h`（消息）、`bulk_gate.h`（节奏）；macOS 剪贴板（包括延迟提供数据的 `RDMPromiseProvider`）在 `session/src/system_clipboard_mac.mm`；服务端由 `MediaHost`、客户端由 `RemoteSession` 接上 rdaccel。测试：`core/tests/test_clipboard_*.cpp`、`test_paste.cpp`（两台 Mac 之间整个的粘贴，断线、取消、远链路），`session/tests/test_system_clipboard_mac.mm`（用私有的 pasteboard，不碰通用剪贴板；`MacPromiseTest` 用 AppKit 读承诺，和别的应用一样），`session/tests/test_media_e2e.cpp`（两端真实连接）。Linux 暂时没有剪贴板后端（第一阶段只做 Mac）。

### 文件（剪贴板版本 4 到 6）

复制的是文件或文件夹时，announce 多一个 `"files"`：每一项的名字、类型（`"k"`：`f` 文件、`d` 文件夹、`l` 符号链接）、大小、权限、修改时间和扩展属性（`"x"`，名字到 base64 值，访达标签之类，每项最多 16 KB，系统自己的记账属性不带），没有内容。对方是版本 3 时不带，它只收到文件名（文本）。

版本 5（4.0.0）：announce 的 `id` 是随机的（小于 2^53，不再每个会话从 1 数），复制的一方记住最近 32 份复制，粘贴的一方按 id 来取的都答。所以正在粘贴的时候任一边又复制了别的，传输照常进行；断线重连后新会话也认得旧的 id。对方是版本 4 时，粘贴的一方把它的 id 和本会话的一个随机数混一下再用，免得和别的会话撞上（这种复制断线后不接着传）。粘贴的一方要的时候才问（`core/include/rdmachine/file_transfer.h`）：

版本 6（7.6.0）：一次最多复制 10,000 项（以前 1000，多的不声不响丢掉）。announce 压过以后还超过 64 KB 时不列出来，只说有几个：`"count":6000`，粘贴的一方在剪贴板上放同样多的文件项，等有应用真的来要地址时才用 list request 取这份复制的清单（`"item":4294967295`，回答里的每一项是名字，不是树）。超过 10,000 项一个都不给，只说 `"count":12000`，粘贴出来的是文件名，同时弹一个提示说明为什么。对端是版本 5 以前的，超过 1000 项就只给文件名。


| 类型 | 方向 | 内容 |
| --- | --- | --- |
| `0x1000C` list request | 粘贴的一方 | JSON `{"announce":3,"id":1,"item":0}`：第 0 项（文件夹）里有什么 |
| `0x1000D` list | 复制的一方 | JSON `{"request":1,"entries":[...]}`，整棵树，第一项是它自己（路径 `""`）；或 `{"request":1,"error":"gone"}` |
| `0x1000E` fetch | 粘贴的一方 | 同 list request 的字段：把第 0 项整个发过来；可以带 `"from":{"p":"sub/b.bin","o":4096,"s":9000,"t":1700000000}` 从那里接着发（见下） |
| `0x1000F` data | 复制的一方 | 二进制，同剪贴板的 data，`id` 是 fetch 的 |
| `0x10010` ack | 粘贴的一方 | 同剪贴板的 ack |
| `0x10011` cancel | 双向 | 同剪贴板的 cancel |
| `0x10012` zdata | 复制的一方 | 4.1.0：同 data，内容是一个 Zstandard 帧（帧头里记着原始大小，最多 1 MB）；只在 fetch 带 `"z":1` 时发 |

压缩（4.1.0）：粘贴的一方在 fetch 里带 `"z":1`，表示它能解 zdata。复制的一方这时把流的每一块（128 KB）用 Zstandard 1 级单独压一下，省下至少 1/32 才发 zdata，否则照常发 data；连续两块压不动，接下来 32 块（4 MB）不试，再试一块（照片、视频、压缩包几乎不花 CPU）。每块单独成帧，没有跨块的状态。头里的 offset、ack 的字节数都按**未压缩**的流算，所以接着传、进度都不受影响；批量通道的待发量按线上的字节算。老的复制方不认 `"z"`，照常发 data；老的粘贴方不带 `"z"`，就收不到 zdata。

data 和 list 走批量通道，节奏见上。几个 fetch 按到的先后一个一个发，一项发完就接着发下一项，不等它最后的 ack（7.6.0；以前要等，一百个小文件就是一百个来回）。ack、fetch、cancel 走消息通道；两个通道之间不保证顺序，cancel 之后晚到的 data 按未知的 id 丢掉。粘贴的一方不要了（在访达里取消）也发 cancel，复制的一方马上不再发，轮到下一个 fetch；已经收到的留着，再粘贴时从那里接着取（7.6.0；以前访达里取消了，整个文件照样传完）。

一项的内容是一个流，像 tar：每条记录是 4 字节小端长度、JSON 头（`{"p":"sub/a.txt","k":"f","s":12,"m":420,"t":1700000000}`，链接带 `"l"`，扩展属性带 `"x"`），普通文件的头后面跟 `s` 字节内容（带 `"o"` 时只跟从第 `o` 字节起的 `s - o` 字节）；最后一条是 `{"end":true}`。

接着传：粘贴的一方断线时记下正在写的那一项（路径、写了多少、宣布时的大小和修改时间），暂存的文件留着；新会话再取这一项时带上 `from`。复制的一方看那个文件没变（大小和修改时间一样），就把排在它前面的普通文件都发成 `"o"` 等于大小的记录（没有内容，粘贴的一方已经有了，核对一下大小），它自己从 `o` 接着发，后面的照常；变了就从头发，不带 `o` 的记录覆盖已有的。旧的复制方不认识 `from`，从头发，结果一样对。路径相对于这一项，接收方拒绝绝对路径、`.`、`..` 和空的部分。粘贴的一方一个文件开始收就告诉扩展（`OnFileStarted`），按收到的多少回报进度，扩展据此把已到的部分先交给系统（见[文件复制粘贴](file-paste.md)的“部分内容”）。

粘贴的一方先写到 `~/Library/Caches/<应用标识>/files/<announce>/<项>/` 下，再交给 File Provider 扩展。暂存的跟着那份复制走：复制不在剪贴板上、也没有在取的，一分钟后连同扩展里的占位项一起删掉（`RemoveStagedCopy`）；会话结束时正在取的留着，等下一个会话（150 秒内）接着取。macOS 上的做法见[文件复制粘贴](file-paste.md)。

## 键盘语言同步

客户端用 Caps Lock、⌃空格或菜单切换输入源（简体拼音 ↔ ABC 等）时，服务端跟着切到对应的输入源。切换不能当按键传：macOS 只对物理键盘的 Caps Lock 切换输入源，注入的 Caps Lock 不起作用。

- 消息：rdaccel 应用消息，类型 `0x10001`（`RDA_MSG_USER_FIRST + 1`，`kInputSourceMessageType`），客户端到服务端，内容是 JSON：`{"id":"com.apple.inputmethod.SCIM.ITABC","name":"简体拼音","language":"zh-Hans","input_method":true,"ascii_capable":false}`。`id` 必填，其余可缺。
- 客户端在会话开始、系统发出“输入源已改变”通知（`kTISNotifySelectedKeyboardInputSourceChanged`）、远程窗口回到前台时发送；和上次发的一样就不重复发。菜单 View → Sync Keyboard Language 可以关掉（默认打开）。
- 服务端按 `ChooseInputSource`（`core/include/rdmachine/input_source_sync.h`）在本机已启用的输入源里挑：同一个 `id` 优先；输入法找同一语言的输入法（先精确匹配 `zh-Hans`，再看主语言 `zh`）；普通键盘布局找能直接打 ASCII 的布局（同语言优先）；都没有就不动。只看会话不跟随。当前已经是它就不重复切换。
- 登录窗口只选键盘布局，不选输入法（3.2.3 起）：登录窗口的用户列表和密码框只接收键盘布局打出的键，选了拼音之类的输入法时打的字全被输入法吞掉。客户端在用输入法时，登录窗口用 ASCII 布局（先 ABC，再 U.S.，再任何 ASCII 布局）；客户端用普通布局时照常匹配。
- 读取和切换输入源用 rdaccel 1.2 的 `rda_current_input_source`、`rda_list_input_sources`、`rda_injector_select_input_source`（macOS Text Input Sources）。服务端菜单和客户端浮窗（勾选“Input Source”时）显示同步结果。

## 客户端输入法（6.2.0）

用客户端本机的输入法打字，候选窗在客户端，组字和上屏由服务端的输入法 RDMachine Input 放进远程应用。设计和实测见[客户端输入法](ime.md)。

- `0x10014` ime（`kImeMessageType`，`core/include/rdmachine/ime_wire.h`），客户端到服务端，用 `rda_viewer_send_input_message` 发，和按键同序：`{"seq":1,"mark":"ni'hao","sel":[6,0]}`（组字更新）、`{"seq":2,"commit":"你好"}`（上屏）、`{"seq":3,"cancel":true}`、`{"seq":4,"mode":"on"|"off"}`（开始/停止用本机输入法）。
- `0x10015` ime state（`kImeStateMessageType`），服务端到客户端，画面连接建立时发一次，之后有变化才发：`{"available":true,"client":true,"secure":false,"app":"com.apple.Safari","seq":1,"caret":{"display":0,"x":1312,"y":384,"w":2,"h":48},"marked":[0,6],"sel":[6,0]}`；`ended` 为真表示组字被远程结束了（点了别处、换了应用）。`caret` 是那块显示器画面的像素（0 = 主画面，1.. = 扩展桌面的显示器），左上角为原点。
- 客户端在“输入法 → 用这台 Mac 的输入法”下发 `mode:"on"`（6.3.0 起不论它当前是拼音还是 ABC），“同步键盘语言”下发 `off`；6.3.1 起键盘语言同步的消息（`0x10001`）在服务端支持时也用 `rda_viewer_send_input_message` 发，和 `mode` 同序。服务端收到 `mode:"on"` 时记下当前输入源、选中 RDMachine Input（`org.rdmachine.inputmethod.Remote`），这期间不理会键盘语言同步。6.5.0 起只在用户改了模式时才切输入源：会话结束不切回（Mac 停在 RDMachine Input，记下的原输入源留到以后），客户端每次连接都说一次自己的模式（`off` 也说），服务端收到 `off` 时才把原输入源放回去；客户端在“用这台 Mac 的输入法”下不再同步键盘语言（除非服务端说接不了客户端的输入法，或 3 秒内什么都没说，即 6.2.0 以前的服务端）；密码框（`secure`）由客户端自己改发原始按键，不再为此发 `off`/`on`。6.5.3 起 `client` 为假时（没有接受输入法的输入框）客户端也发原始按键，不再自己组字、不画小浮层；RDMachine Input 只在输入框表明能输入（答得出选区，或接住了组字）后才报 `client` 为真。原因：从后台进程选中输入法，macOS 不能可靠地让前台应用接受（见[客户端输入法](ime.md)），以前每次连接都切一来一回。上屏时等输入法回执最多 100 ms（这期间后面的按键排队）；没有接受输入法的输入框或没有回执时，按文字注入（`RDA_INPUT_TEXT`）。
- 光标位置不等组字就报（6.3.0）：输入框获得焦点时，以及服务端注入鼠标抬起、按键抬起后约 60 ms，客户端打第一个字时候选窗就在对的地方。
- 6.6.0 起服务端在 ime state 里带 `"keys":true`：它在每个键到达时判这个键该交给输入法还是当按键（[客户端输入法](ime.md) 6.6）。客户端对这样的服务端，在用本机输入法的模式下把每个键（按下、抬起、修饰键）编号发 `{"seq":4,"ack":2,"key":{"id":7,"im":true,"field":true,"ev":[[5,17,0]],"then":[{"seq":4,"ack":2,"mark":"n","sel":[1,0]}]}}`：`im` 为真表示本机输入法吃了这个键（只有按下，被吃掉的抬起不发）；`field` 是按下时客户端以为那边有没有接受输入法的输入框（只在这个判断决定了键的去向时带：快捷键、抬起、修饰键、本机是 ABC 时不带）；`ev` 是这个键的原始按键（`[kind, HID 用法, RDA_MOD_*]`，输入法吃掉的键也带上它的按下，供服务端当按键打）；`then` 是输入法处理这个键时说的组字、上屏、取消，放在原始按键之前进去。服务端判：客户端当按键发、那边却有输入框（`field` 为假），这个键不用，状态里 `back` 设为它的编号；输入法吃了、那边却没有输入框，这个键当按键打（按下立刻抬起），`then` 不用，`typed` 设为它的编号（一段作废只报第一个）；客户端还不知道组字作废时又有了输入框，它下一个被输入法吃掉的键也退回。状态里的 `judged` 是服务端发这条状态时已经判到的最后一个键（单独变化不发状态，随别的变化一起发；客户端可能在等的键当按键进去时强制发一次），客户端在听到“有输入框”而还有可能被退回的键没判时，先压住新打的键。所有 ime 消息都带 `ack`：客户端听到的 `back`、`typed` 中较大的那个。`ack` 小于 `back` 的消息全部不用（客户端从 `back` 那个键起按原顺序重新处理所有键）；`ack` 小于 `typed` 的消息里组字、上屏、取消不用，按键照判。不说 `keys` 的服务端照旧收原始按键；旧客户端不发 `key`，`ack` 为 0，照旧。
- 7.1.0 起带菜单栏图标的服务端在 ime state 里带 `"badge":true`：它在菜单栏图标上显示客户端正在用的输入法（[客户端输入法](ime.md) 7.6）。客户端对这样的服务端，在用本机输入法的模式下，输入源变了就发 `{"seq":9,"ack":3,"source":{"id":"com.apple.inputmethod.SCIM.ITABC","icon":"<32 位十六进制>"}}`：`icon` 是图标 PNG 的 SHA-256 前 16 字节（小写十六进制），没有图标时为空串。服务端没有这个图标时在状态里带 `"need_icon":"<指纹>"`，客户端再发一次同样的消息并带上 `"png":"<base64>"`（不超过 32 KB，连同 base64 和 JSON 装得进 rdaccel 64 KB 的输入消息；`icon` 不能为空）。`source` 不占编号：`seq` 是客户端最后发的那条，不变；服务端不拿它做 `ack` 判断。不说 `badge` 的服务端客户端不发；旧服务端收到也只当认不出的消息丢掉。
- 服务端的 agent 在 `~/Library/Application Support/RDMachine/ime.sock` 等 RDMachine Input 连进来（只认同一个证书签的程序），帧格式同守护进程和 agent 之间。RDMachine Input 由 `rdmachine-service install` 装到 `/Library/Input Methods`；用户要在系统设置 → 键盘 → 输入法里手动加一次，服务端菜单里有入口。
- 6.4.0 起 ime state 的 `seq` 是“这个 `caret` 已经反映到哪条 ime 消息”：服务端输入法找到这个位置时，第一条还没放进去的组字、上屏或取消之前的所有消息（`mode` 不进输入法，不改变输入框，算已反映），不再是服务端最近收到的那条；报告里没有位置时 `seq` 不变。客户端据此判断：`seq + 1` 不小于当前组字第一条组字消息的序号，就是这段组字的起点；不小于刚上屏那条的序号，就是上屏后的新位置。新增 `field`（非零整数）：服务端那边换了一个输入框时变，同一个输入框失去焦点又马上拿回来时不变；客户端在它变化时丢掉记着的上一个输入框的位置。旧客户端忽略它。
- 上屏的回执按 agent 自己的编号对（6.4.0）：agent 发给 RDMachine Input 的组字、上屏、取消都带一个 `id`（agent 运行期间一直递增，客户端的序号每次连接从 1 重来），回执带同一个 `id`；输入法 100 ms 内没回执时不再按文字注入，留给输入法自己放（之后它若回执“没放进去”，再按文字注入）。只有输入法明确说放不进去，或根本没有接受输入法的输入框时，才按文字注入。RDMachine Input 的报告带 `after`（报告时已放进去的最后一个 `id`）和 `ctl`（哪个控制器，一个输入框一个），“系统结束了组字”带被结束的那条组字的 `id`，agent 只把当前这段组字的结束告诉客户端。

## 会话统计

客户端远程窗口右上角的调试浮窗用服务端的数据：服务端会话期间大约每秒发一次 rdaccel 应用消息，类型 `0x10002`（`RDA_MSG_USER_FIRST + 2`，`kSessionStatsMessageType`），服务端到客户端，内容是 JSON（`core/include/rdmachine/session_stats.h`）：

```json
{"transport":"udp","width":2880,"height":1800,"encoded_fps":57.5,"captured_fps":60,
 "bitrate_kbps":3200,"target_kbps":8000,"bandwidth_kbps":120000,"rtt_ms":18.2,
 "recent_loss_pct":0.4,"total_loss_pct":1.5,"frames_dropped_congestion":3,
 "encoder":"VideoToolbox HEVC (low-latency)","input_source":"简体拼音","view_only":false,"text_mode":false,
 "audio":"on","audio_kbps":162.5}
```

速率由 `LiveStatsSampler` 从 rdaccel 的累计计数算出；`bitrate_kbps` 是网络上实际发出的，重发和丢包保护的包都算（7.6，以前只算有效数据）；`rtt_ms`、`bandwidth_kbps` 为 0、丢包为负数表示还没有测量。丢包是真正丢失的包：rdaccel 判定丢失并重传、之后又没有收到原包确认的（`packets_lost - packets_spurious`，rdaccel 1.3），只是晚到的不算。浮窗显示哪些项、背景透明度由客户端菜单 View → Statistics 决定，服务端总是发全部字段。`transport` 固定是 `udp`（6.0 以前的客户端要显示它）。浮窗的“流量累计”不在报告里：客户端自己数收到的字节（`RemoteSession::BytesReceived`，rdaccel 的载荷，不含包头和重传）。

修订 3 加了声音的两项（旧客户端忽略）：`audio` 是声音的状态：`off`（这次会话没有声音）、`starting`、`on`（正在传）、`silent`（在传，但被控 Mac 现在没声音，一个包都不发）、`paused`（客户端暂停了）、`no_permission`（服务端没有“系统声音录制”权限）、`failed`（采集失败，rdaccel 每 2 秒再试）；`audio_kbps` 是最近一秒声音的码率，和 `bitrate_kbps` 同一个口径（也算在 `bitrate_kbps` 里）。Mac 客户端浮窗的“声音”一项（默认不显示）：`Audio: 96 kbps · buffer 32 ms · lost 0.1%`、`Audio: silent`、`Audio: paused`、`Audio: off (server setting)`、`Audio: off (server needs the System Audio Recording permission)`、`Audio: off (login window)`、`Audio: off (over TCP there is no sound)`、`Audio: off (reconnect to hear sound)`（这次连接开始时菜单里关着声音，后来打开了）、`Audio: off (older server)`（只在协商出的修订低于 3 时）；码率来自服务端，缓冲和丢失来自本机的 `rda_viewer_stats`。

## 客户端的情况

7.6.2。有些毛病只在客户端看得见：画面到了却没有显示，几秒钟听不到服务端，解码失败。客户端自己的日志留在那台 Mac 上，从被控端看不到，所以它把看到的用数字报给服务端，服务端写进自己的日志。

- **消息**：rdaccel 应用消息，类型 `0x10018`（`RDA_MSG_USER_FIRST + 0x18`，`kClientReportMessageType`），客户端到服务端，JSON。没有应答；旧服务端忽略，旧客户端不发。
- **只有数字、版本号和几个固定的词**：不写按键、文字、剪贴板，也不写窗口、应用、文件的名字。以后加字段照这一条。服务端把收到的词限制在 32 个字母、数字、点、横线以内，换不了行。
- **`who`**：会话开始时一次，会话迁移以后再说一次（换了一份日志）。

```json
{"who":{"version":"7.6.2","build":218,"system":"27.3","width":1408,"height":880,"scale":2,"full_screen":true,
 "lost":"connection_lost","away_s":14.2}}
```

`width`、`height` 是窗口里画面那部分的点数。`lost`、`away_s` 只在这个窗口上一次会话是断掉的时候有：客户端看到的原因，隔了多久才连回来。

- **`seen`**：大约每分钟一次，说的是上次以来；什么都没有发生就不发。听不到服务端、解码失败以后，最早 10 秒就发。会话结束前再发一次。

```json
{"seen":{"seconds":60,"came":512,"shown":498,"late":4.2,"latest":31,"enlarging":1.2,"answers":37,"answer":230.5,"slowest":410,
 "silences":2,"silent_s":6.5,"decode_errors":1,"keyframes":3}}
```

| 字段 | 说明 |
| --- | --- |
| `came` / `shown` | 从网络来的画面 / 上了屏的。来得太密时，中间的被下一张盖过去，不算问题 |
| `late` / `latest` | 一张画面从到达到上屏的毫秒数：平均、最多（包括复制和放大） |
| `enlarging` | 其中放大用的毫秒数，最多（见[1 倍画面放大](upscaler.md)） |
| `answers`、`answer` / `slowest` | 静止画面上的操作得到画面回应的次数，和平均、最慢的毫秒数：浮窗的“操作到画面” |
| `silences`、`silent_s` | 几秒钟听不到服务端的次数，最长多少秒 |
| `decode_errors` / `keyframes` | 解不开的画面 / 要过的关键帧 |

- **`microphone`**（7.7.0）：给那边用的麦克风关上时说一次，这一次开了多久、发了多少包（20 毫秒一包）、打开后多少毫秒有声音、多少毫秒后开始消除回声（负数：没有）、前 5 秒和之后的平均响度（dBFS）。只有数字，不含声音。

```json
{"microphone":{"seconds":35.2,"packets":1760,"start_ms":310,"cancel_ms":3200,"first_db":-31.5,"after_db":-28}}
```

- **服务端日志**：`client: RDMachine 7.6.2 (218), macOS 27.3, window 1408x880 at 2x, full screen; back 14 s after connection_lost`，`client: 60 s: 512 pictures came, 498 shown 4 ms after coming (at most 31), …`。`session started` 那一行另有 `client 7.6.0` 这样的版本号，取自 `hello`，所以更早的客户端也看得出来。

实现：`core/include/rdmachine/client_report.h`（消息和日志的写法）；客户端 `client/report_book.h`（什么时候该报、报什么）和 `client/remote_window.mm`；服务端在 `MediaHost::OnMessage`。测试：`core/tests/test_client_report.cpp`、`client/tests/test_report_book.cpp`、`client/tests/test_window_input.mm`（`WindowReport`），`session/tests/test_media_e2e.cpp`（`MediaE2ELog`）。

## 实现

- 服务端：`ServerSession`（`core/include/rdmachine/server_session.h`）是不做 I/O 的状态机，按上面的规则处理每条消息；平台相关的部分（PAM 校验密码、启动 rdaccel Host）由 `ServerDelegate` 提供。`ControlServer` 在 TLS 上为每个连接开一个线程驱动它，负责 5 秒没收到消息发 `ping`、15 秒收不到消息发 `bye`（`idle_timeout`）后关闭。
- 限流、一次性令牌：`core/include/rdmachine/auth_guards.h`。
- 客户端：`ConnectAndStartSession`（`core/include/rdmachine/control_client.h`）走完 TLS、指纹确认、`hello`、`auth`、`session_request`，成功后把控制连接留给调用方在会话期间使用。除了上表的错误码，客户端还会报 `connect_failed`、`untrusted_server`、`timeout`、`connection_closed`、`bad_message`。
- 客户端的会话：`RemoteSession`（`session/include/rdmachine/session/remote_session.h`），管控制连接、画面连接、迁移和怎么结束。
- 测试：`core/tests/test_server_session.cpp`（状态机）和 `core/tests/test_control.cpp`（本机回环端到端，包括指纹拒绝、限流、忙、坏帧、空闲超时、等几个来回）；`session/tests/test_remote_session.cpp`（客户端的会话对一个没有屏幕的服务端：消息的先后、迁移、暂停、等多久、怎么结束）和 `test_daemon.cpp`（守护进程对假的 agent）；剪贴板见上面的“剪贴板”一节。

## 错误码

| 错误码 | 出现在 | 含义 |
| --- | --- | --- |
| `bad_credentials` | `auth_result` | 账号或密码不对 |
| `not_console_user` | `auth_result` | 账号不是当前已登录图形会话的用户（在登录窗口时任何账号都可以） |
| `rate_limited` | `auth_result` | 失败太多，看 `retry_after_ms` |
| `bad_message` | `error` | 消息格式不对 |
| `unexpected` | `error` | 消息不符合当前状态 |
| `incompatible` | `error` | 协议版本不一致 |
| `no_display` | `error` | 请求的显示器不存在 |
| `capture_denied` | `error` | 服务端没有“屏幕录制”权限，无法开始会话 |
| `busy` | `error` | 已有会话在进行（一次只服务一个客户端） |
| `unavailable` | `error` | 装成服务时：该接手的 agent（登录窗口或用户会话的）还没起来，过一会儿再连 |
| `internal` | `error` | 服务端内部错误，详情看服务端日志 |

## 不做的

以前在这里列为“以后会加”的，现在的状态（见[决定](decisions.md)的“范围收口”“保持登录”“便捷优先”）：

- 已经做了：登录窗口和锁屏时的连接、会话迁移（3.0）；断线后自动重连（3.1）；多块屏的桌面（4.0，“扩展桌面”）；客户端麦克风传到被控端（7.7，“麦克风”）。
- 不做：公钥登录（`enroll_key`、`auth` 的 `key` 方式，改成了记住密码）；被控端审批弹窗、双因素认证；在服务端几块真实显示器之间切换（选了扩展桌面）；隐私屏；TCP 上的声音；换网络不断线的连接 ID（Tailscale 的地址不随网络变）。
- 6.0.0 删掉的：画面的 TCP 备用通道、配对码登录、视频编码设置（H.264）、Linux 支持、dmg 和 zip 打包。
