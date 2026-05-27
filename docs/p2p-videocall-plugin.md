# P2P VideoCall Plugin 对接文档

## 1. 设计目标

`janus.plugin.p2p_videocall` 是一个纯信令插件：

- Janus 只负责用户注册、呼叫状态管理和 SDP/JSEP 转发。
- 音视频、DataChannel 媒体流不经过 Janus。
- 双方媒体必须直接通过浏览器/终端之间的 `RTCPeerConnection` 传输。
- 这可以显著降低 Janus 的带宽占用，但前提是双方 NAT 穿透要成功，通常需要可用的 STUN/TURN。


## 2. 和官方 VideoCall 的区别

和官方 `janus.plugin.videocall` 最大的区别是：

- 官方 `VideoCall` 是 Janus 参与媒体转发。
- 当前 `P2P VideoCall` 插件只转发信令，不处理 RTP/RTCP。

因此客户端接入时有一个非常重要的约束：

- 不要把这个插件当成“Janus WebRTC 对端”。
- 不要使用 `pluginHandle.createOffer()`、`pluginHandle.createAnswer()`、`pluginHandle.handleRemoteJsep()` 这类面向 Janus PeerConnection 的 API 来承载真实媒体协商。
- 正确做法是：业务侧自己创建原生 `RTCPeerConnection`，再把生成的 SDP 通过 Janus 插件消息发给对端。


## 3. 推荐客户端架构

推荐把 Janus 仅作为信令通道使用：

1. 客户端连接 Janus。
2. `attach` 到 `janus.plugin.p2p_videocall`。
3. 本地自行创建 `RTCPeerConnection`。
4. 采集本地媒体后加到本地 `RTCPeerConnection`。
5. 本地生成 `offer`/`answer`。
6. 通过 Janus 插件消息发送 `register`、`call`、`accept`、`set`、`hangup`。
7. 在 `onmessage` 中接收对端转发来的 `jsep`，然后喂给你自己的 `RTCPeerConnection`。


## 4. 事件模型

这个插件采用和官方 `VideoCall` 类似的异步风格：

- 客户端发请求后，Janus 先返回 `ack`。
- 真正的业务结果会通过插件事件异步返回。
- 对主叫来说，`calling` 和 `ringing` 是两个不同阶段：
- `calling`：服务端已接受呼叫请求并开始投递。
- `ringing`：被叫已经成功收到 `incomingcall`，前端可以展示“振铃中”。
- 成功事件结构固定为：

```json
{
  "p2p_videocall": "event",
  "result": {
    "event": "registered"
  }
}
```

- 错误事件结构固定为：

```json
{
  "p2p_videocall": "event",
  "error_code": 476,
  "error": "Username already taken"
}
```


## 5. 状态机

插件内部维护了以下状态：

- `unregistered`：当前 handle 还没有注册用户名。
- `idle`：已注册，空闲。
- `calling`：已发起呼叫，等待对方接受。
- `ringing`：收到来电，等待本端接受。
- `incall`：双方已完成一次信令握手，处于通话中。


## 6. 请求接口

### 6.1 `register`

请求：

```json
{
  "request": "register",
  "username": "alice"
}
```

成功事件：

```json
{
  "p2p_videocall": "event",
  "result": {
    "event": "registered",
    "username": "alice"
  }
}
```

失败场景：

- `username` 为空。
- 当前 handle 已经注册过。
- 用户名已被占用。


### 6.2 `list`

请求：

```json
{
  "request": "list"
}
```

成功事件：

```json
{
  "p2p_videocall": "event",
  "result": {
    "event": "list",
    "list": [
      {
        "username": "alice",
        "status": "idle"
      },
      {
        "username": "bob",
        "status": "incall"
      }
    ]
  }
}
```


### 6.3 `call`

由主叫发起，必须携带本地生成的 `offer`。

请求体：

```json
{
  "request": "call",
  "username": "bob"
}
```

携带的 `jsep`：

```json
{
  "type": "offer",
  "sdp": "v=0..."
}
```

主叫收到成功事件：

```json
{
  "p2p_videocall": "event",
  "result": {
    "event": "calling",
    "username": "bob"
  }
}
```

如果来电已经成功投递给被叫，主叫还会额外收到一个 `ringing` 事件：

```json
{
  "p2p_videocall": "event",
  "result": {
    "event": "ringing",
    "username": "bob"
  }
}
```

被叫收到来电事件，并附带主叫 `offer`：

```json
{
  "p2p_videocall": "event",
  "result": {
    "event": "incomingcall",
    "username": "alice"
  }
}
```

同时事件会携带：

```json
{
  "type": "offer",
  "sdp": "v=0..."
}
```

失败场景：

- 未注册。
- 本端不在 `idle` 状态。
- 缺少 `offer`。
- 呼叫自己。
- 对端不存在。
- 对端忙。

说明：

- `calling` 适合表示“呼叫请求已提交并被服务端接受”。
- `ringing` 适合表示“被叫确实已经收到来电通知”。
- 建议客户端同时处理这两个事件，而不是只依赖本地定时器来模拟振铃。


### 6.4 `accept`

由被叫接受呼叫，必须携带本地生成的 `answer`。

请求体：

```json
{
  "request": "accept"
}
```

携带的 `jsep`：

```json
{
  "type": "answer",
  "sdp": "v=0..."
}
```

被叫收到成功事件：

```json
{
  "p2p_videocall": "event",
  "result": {
    "event": "accepted",
    "username": "alice"
  }
}
```

主叫收到接受事件，并附带 `answer`：

```json
{
  "p2p_videocall": "event",
  "result": {
    "event": "accepted",
    "username": "bob"
  }
}
```

失败场景：

- 未注册。
- 当前没有待接听来电。
- 缺少 `answer`。
- 呼叫方已离线或状态失效。


### 6.5 `set`

用于会中重协商，比如：

- 新增/移除音视频轨。
- 触发 ICE restart。
- 更新 DataChannel 相关协商。

如果只发业务上的“设置已更新”而不携带 SDP，也可以发送空 `set`。

请求体：

```json
{
  "request": "set"
}
```

可选携带的 `jsep`：

```json
{
  "type": "offer",
  "sdp": "v=0..."
}
```

本端收到：

```json
{
  "p2p_videocall": "event",
  "result": {
    "event": "set"
  }
}
```

对端如果收到了新的协商 SDP，会收到：

```json
{
  "p2p_videocall": "event",
  "result": {
    "event": "update",
    "username": "alice"
  }
}
```

同时附带新的 `jsep`。


### 6.6 `trickle`

用于转发 ICE candidate。

注意：

- 这里说的 `trickle` 是插件自定义请求。
- 不要使用 Janus 顶层 API 的 `trickle` 消息。
- 因为这个插件不是 Janus 媒体对端，candidate 也应该走插件消息转发。

单个 candidate：

```json
{
  "request": "trickle",
  "candidate": {
    "candidate": "candidate:...",
    "sdpMid": "0",
    "sdpMLineIndex": 0
  }
}
```

批量 candidate：

```json
{
  "request": "trickle",
  "candidates": [
    {
      "candidate": "candidate:...",
      "sdpMid": "0",
      "sdpMLineIndex": 0
    }
  ]
}
```

本端收到：

```json
{
  "p2p_videocall": "event",
  "result": {
    "event": "trickle"
  }
}
```

对端收到：

```json
{
  "p2p_videocall": "event",
  "result": {
    "event": "trickle",
    "username": "alice",
    "candidate": {
      "candidate": "candidate:...",
      "sdpMid": "0",
      "sdpMLineIndex": 0
    }
  }
}
```

如果转发的是批量 candidate，对端收到的会是 `candidates` 数组。


### 6.7 `hangup`

请求：

```json
{
  "request": "hangup",
  "reason": "user clicked hangup"
}
```

本端收到：

```json
{
  "p2p_videocall": "event",
  "result": {
    "event": "hangup",
    "username": "alice",
    "reason": "user clicked hangup"
  }
}
```

对端收到：

```json
{
  "p2p_videocall": "event",
  "result": {
    "event": "hangup",
    "username": "alice",
    "reason": "user clicked hangup"
  }
}
```

说明：

- `hangup` 既可以结束已建立通话，也可以取消呼出或拒绝来电。
- 如果一个 handle 被销毁，对端会收到 `hangup`，原因通常是 `Peer disconnected`。


## 7. 错误码

当前插件使用的主要错误码：

- `470`：没有消息体。
- `471`：JSON 不是对象。
- `472`：请求类型非法。
- `473`：需要先注册。
- `475`：缺少必填字段。
- `476`：用户名已被占用。
- `477`：当前 handle 已注册。
- `478`：目标用户名不存在。
- `480`：本端或对端正忙。
- `481`：当前没有可处理的呼叫。
- `482`：缺少 JSEP。
- `483`：JSEP 非法。
- `499`：未知错误。


## 8. 推荐浏览器端流程

### 8.1 主叫

1. `attach` 到插件。
2. 发送 `register`。
3. 创建本地 `RTCPeerConnection`。
4. 添加本地音视频轨。
5. `pc.createOffer()`。
6. `pc.setLocalDescription(offer)`。
7. 发送 `call`，并把 `offer` 放在 `jsep` 字段。
8. 收到 `calling` 后更新 UI 为“呼叫已发出”。
9. 收到 `ringing` 后更新 UI 为“对端振铃中”。
10. 等待收到 `accepted` + `jsep(answer)`。
11. `pc.setRemoteDescription(answer)`。


### 8.2 被叫

1. `attach` 到插件。
2. 发送 `register`。
3. 收到 `incomingcall` + `jsep(offer)`。
4. 创建本地 `RTCPeerConnection`。
5. 添加本地音视频轨。
6. `pc.setRemoteDescription(offer)`。
7. `pc.createAnswer()`。
8. `pc.setLocalDescription(answer)`。
9. 发送 `accept`，并把 `answer` 放在 `jsep` 字段。


### 8.3 重协商

1. 任意一方触发 `pc.createOffer()` 或 `pc.createAnswer()`。
2. 发送 `set` + `jsep`。
3. 对端收到 `update` + `jsep` 后更新自己的 PeerConnection。


## 9. ICE Candidate 建议

当前插件已经支持通过普通插件消息转发 ICE candidate：

- 使用自定义请求 `request: "trickle"`。
- 支持单个 `candidate`。
- 支持批量 `candidates`。

推荐实践：

- 优先开启 trickle ICE，提高建链速度和成功率。
- 如需表示 candidate 收集完成，可以在业务层约定一个 `completed` 对象并通过 `trickle` 转发。
- 如果你的客户端更偏简单，也可以关闭 trickle，等完整 SDP 后再走 `call/accept/set`。

如果你后续还想继续增强，可以考虑补：

- `reject`
- `busy`
- 呼叫超时
- 鉴权


## 10. NAT 与 TURN 建议

因为媒体不经过 Janus，所以跨局域网能否打通主要取决于 ICE 能否成功：

- 至少配置一个公网可访问的 STUN。
- 在移动网络、对称 NAT、企业内网场景下，通常必须提供 TURN。
- 如果没有 TURN，跨网 P2P 成功率会明显下降。


## 11. 服务端行为总结

当前插件实现具备以下特性：

- 用户名注册与唯一性校验。
- 主叫/被叫状态机区分为 `calling` 和 `ringing`。
- 主叫可收到显式 `ringing` 事件，便于前端准确展示振铃状态。
- 呼叫建立、接受、挂断、重协商。
- 对端断开时自动回收关联状态。
- `query_session` 可返回当前注册与通话状态。
- 采用统一错误事件格式，便于客户端处理。


## 12. 已知边界

当前版本刻意保持简单，因此有这些边界：

- 不做账号鉴权。
- 不做离线消息。
- 不做多设备同名登录。
- 不做呼叫超时自动回收。

如果你后续要上生产，建议优先补：

1. `reject/busy` 显式事件。
2. 呼叫超时。
3. 用户鉴权和会话绑定。
4. 可选的离线通知或多端策略。
