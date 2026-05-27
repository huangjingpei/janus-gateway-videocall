# Janus Gateway 信令插件客户端接入文档

> 本文档涵盖三个纯信令（signaling-only）视频通话插件的浏览器端接入方式。
> 所有媒体流均在浏览器之间直连（P2P），Janus 只负责转发信令。

---

## 目录

1. [插件概览](#插件概览)
2. [通用接入流程](#通用接入流程)
3. [插件 A：janus.plugin.p2p_videocall（点对点）](#插件A)
4. [插件 B：janus.plugin.12n_videocall（1呼N fanout）](#插件B)
5. [插件 C：janus.plugin.n21_videocall（N呼1 队列）](#插件C)
6. [WebRTC 媒体处理通用代码](#webrtc-通用代码)
7. [Demo 页面](#demo-页面)

---

## 插件概览

| 特性 | P2P (v0.0.4) | 1-to-N / 12n (v0.0.3) | N-to-1 / n21 (v0.0.3) |
|---|---|---|---|
| 插件名 | `janus.plugin.p2p_videocall` | `janus.plugin.12n_videocall` | `janus.plugin.n21_videocall` |
| 呼叫模式 | 1对1，点对点 | 1个主叫 → N个被叫同时呼 | N个主叫排队 → 1个被叫选择接听 |
| 接听行为 | 被叫手动接听 | 任一被叫接听，其余自动取消 | 被叫从队列中选择一个接听 |
| **拒接 (reject)** | ✅ 被叫可明确拒接来电 | ✅ 被叫可拒接特定/全部被叫 | ✅ 被叫可拒接队列中特定/全部主叫 |
| **占线检测 (busy)** | ✅ 对方非空闲时返回 busy 错误 | ✅ 已有通话时返回 busy 错误 | ✅ 已在通话或队列中时返回 busy 错误 |
| **超时回收 (timeout)** | ✅ 60s ringing 未响应自动拒接 | ✅ 60s per-invite ringing 自动拒接 | ✅ 30s 队列等待自动退出 |
| Demo 页面 | `p2p-videocall.html` | `12n-videocall.html` | `n21-videocall.html` |

---

## 通用接入流程

三个插件的**初始化、注册、事件循环**完全一致：

### 1. 引入依赖

```html
<script src="https://cdn.jsdelivr.net/npm/webrtc-adapter@8/out/adapter.min.js"></script>
<script src="https://cdn.jsdelivr.net/npm/jquery@3.7.1/dist/jquery.min.js"></script>
<script src="janus.js"></script>
<script src="your-plugin-demo.js"></script>
```

### 2. 初始化 Janus 会话

```javascript
var janus = null;
var pluginHandle = null;

function startJanus() {
    janus = new Janus({
        server: server,          // 见 settings.js
        iceServers: iceServers, // 见 settings.js
        success: attachPlugin,
        error: function (err) { console.error("Janus init failed:", err); },
        destroyed: function () { window.location.reload(); }
    });
}

function attachPlugin() {
    janus.attach({
        plugin: "janus.plugin.p2p_videocall", // 替换为对应插件名
        opaqueId: "myapp-" + Janus.randomString(12),
        success: function (handle) {
            pluginHandle = handle;
            // 现在可以发送 register 了
        },
        error: function (err) { console.error("Attach failed:", err); },
        onmessage: function (msg, jsep) {
            // 处理服务端推送的事件（见各插件章节）
            handlePluginMessage(msg, jsep);
        },
        oncleanup: function () { console.log("Plugin cleanup"); }
    });
}

// 页面加载后启动
$(document).ready(function () {
    if (!Janus.isWebrtcSupported()) { alert("浏览器不支持 WebRTC"); return; }
    Janus.init({ debug: true, callback: startJanus });
});
```

### 3. 注册用户名

```javascript
function register(username) {
    pluginHandle.send({ message: { request: "register", username: username } });
}

// 收到注册成功事件
function handlePluginEvent(result) {
    if (result.event === "registered") {
        console.log("注册成功:", result.username);
    }
}
```

### 4. 注销

```javascript
function unregister() {
    pluginHandle.send({ message: { request: "unregister" } });
}
```

---

## 插件 A

### 插件名

```
janus.plugin.p2p_videocall
```

### 请求列表

| 请求 | 说明 | 是否需要 JSEP |
|---|---|---|
| `register` | 注册用户名 | 否 |
| `unregister` | 注销 | 否 |
| `list` | 获取在线用户列表 | 否 |
| `call` | 发起呼叫（指定对方 username） | **是**（SDP offer） |
| `accept` | 接听来电 | **是**（SDP answer） |
| **`reject`** | **拒接来电（被叫在 RINGING 状态下发送）** | 否 |
| `set` | 通话中重新协商（renegotiation） | 可选 |
| `trickle` | 发送 ICE candidate | 否 |
| `hangup` | 挂断（通话结束后正常挂断） | 否 |

> **注意**：`reject` 与 `hangup` 的区别——`reject` 是被叫在来电响铃阶段明确拒绝，主叫收到 `"rejected"` 事件；`hangup` 是通话建立后或主叫主动取消呼叫时使用，对端收到 `"hangup"` 事件。

### 服务端事件

| 事件 | 触发条件 | 附带 JSEP |
|---|---|---|
| `registered` | 注册成功 | 否 |
| `unregistered` | 注销成功 | 否 |
| `list` | 收到用户列表 | 否 |
| `incomingcall` | 收到来电 | **是**（SDP offer） |
| `calling` | 呼叫已发出（等待对方响应） | 否 |
| `ringing` | 对方正在响铃 | 否 |
| `accepted` | 对方接听了 | **是**（SDP answer） |
| **`rejected`** | **对方拒接来电 / ringing 超时自动拒接** | 否 |
| `hangup` | 通话结束（任意一方挂断） | 否 |
| `trickle` | 收到对方 ICE candidate | 否 |
| `update` | 对方发起 renegotiation | **是**（新 SDP offer/answer） |

### 错误码

| 错误场景 | 返回信息 |
|---|---|
| 未注册就操作 | `{ "error": "Register first" }` |
| 对方不在线 | `{ "error": "... not found" }` |
| **对方占线 (busy)** | `{ "error": "... already in a call" }` |
| 非法状态操作（如未在通话中 hangup） | `{ "error": "... not in a call" }` |

### 客户端完整呼叫流程

```
[主叫]                          [被叫]
   |                                 |
   |-- register -->                   |
   |<-- registered --               |
   |                                 |
   |-- list -->                     |-- list -->
   |<-- list --                     |<-- list --
   |                                 |
   |-- call (offer) -->             |
   |   (plugin 转发)               |
   |                                 |<-- incomingcall (offer) --
   |                                 |
   |                                 |  ┌─ accept (answer) -->  (接听)
   |<-- accepted (answer) --       |
   |                                 |
 ==== 媒体直连 (PeerConnection) ====
   |                                 |
   |<== MEDIA (P2P) ==>>        |
   |<<== MEDIA (P2P) ==         |
   |                                 |
   |-- hangup -->                  |-- hangup -->
   |<-- hangup --                  |<-- hangup --
   |
   |  或（拒接场景）：
   |<-- calling --                  |
   |<-- ringing --                 |
   |                                 |  ┌─ reject ---------->  （拒接）
   |<-- rejected (reason="...") --  |
   |
   |  或（超时场景）：
   |<-- rejected (reason="Ringing timeout") --  (60s 无响应自动拒接)
```

### JavaScript 关键代码片段

```javascript
// 发起呼叫
async function placeCall(peerUsername) {
    var offer = await pc.createOffer();
    await pc.setLocalDescription(offer);
    pluginHandle.send({
        message: { request: "call", username: peerUsername },
        jsep: pc.localDescription
    });
}

// 接听来电
async function acceptCall(incomingOffer) {
    await pc.setRemoteDescription(new RTCSessionDescription(incomingOffer));
    var answer = await pc.createAnswer();
    await pc.setLocalDescription(answer);
    pluginHandle.send({
        message: { request: "accept" },
        jsep: pc.localDescription
    });
}

// 处理服务端事件
function handlePluginEvent(result, jsep) {
    if (result.event === "incomingcall") {
        // 保存 offer，等待用户点击"接听"或"拒接"
        pendingOffer = jsep;
        showIncomingCallUI(result.username);
    } else if (result.event === "accepted") {
        pc.setRemoteDescription(new RTCSessionDescription(jsep));
    } else if (result.event === "rejected") {
        // 对方拒接了来电（或 ringing 超时）
        console.log("来电被拒接:", result.reason);
        cleanupCall();
        showRejectedUI(result.reason);
    } else if (result.event === "trickle") {
        if (result.candidate) addIceCandidate(result.candidate);
        if (result.candidates) result.candidates.forEach(addIceCandidate);
    } else if (result.event === "hangup") {
        cleanupCall();
    }
}

// 拒接来电
function rejectCall() {
    pluginHandle.send({ message: { request: "reject" } });
    hideIncomingCallUI();
}
```

---

## 插件 B

### 插件名

```
janus.plugin.12n_videocall
```

### 与 P2P 的差异

1. **`call` 请求可以指定多个被叫**：
   - 单个被叫：`{ request: "call", username: "alice" }`
   - 多个被叫：`{ request: "call", usernames: ["alice", "bob", "carol"] }`

2. **新增 `reject` 请求**：被叫可拒接特定 caller（指定 `username`）或拒接全部 pending callers（不传 username）。被拒接的 caller 收到 `"rejected"` 事件。

3. **新增事件 `cancelled`**：当被叫接听了其他人的呼叫时，主叫端其余 pending 的被叫会收到此事件（而非 `hangup`）。
4. **新增事件 `rejected`**：被叫主动拒接、或 ringing 超时时，caller 收到此事件。

5. **Ringing 超时**：每个 invite 有独立的 60 秒超时，到期后自动向 caller 发送 `"rejected"` 事件（reason: "Ringing timeout"）。

6. **`accepted` 事件**：主叫端收到，表示有任一被叫已接听。

### 请求列表（新增/变更）

| 请求 | 说明 | 是否需要 JSEP |
|---|---|---|
| `register` | 注册用户名 | 否 |
| `unregister` | 注销 | 否 |
| `list` | 获取在线用户列表 | 否 |
| `call` | 支持 `username`（单用户）或 `usernames`（数组） | **是**（SDP offer） |
| `accept` | 需指定 `username`（要接听的 caller 名字） | **是**（SDP answer） |
| **`reject`** | **被叫拒接特定/全部 pending caller** | 否 |
| `set` | 重新协商 | 可选 |
| `trickle` | 发送 ICE candidate | 否 |
| `hangup` | 挂断 | 否 |

### 服务端事件（新增）

| 事件 | 说明 | 附带 JSEP |
|---|---|---|
| `calling` | 新增 `targets` 字段（数组，显示所有被邀请的用户名） | 否 |
| `ringing` | 被叫正在响铃 | 否 |
| `incomingcall` | 新增 `fanout_count` 字段 | **是**（offer） |
| **`rejected`** | **被叫拒接 / ringing 超时自动拒接**（附 `reason` 和 `username`） | 否 |
| `cancelled` | 呼叫被取消（另一被叫已接听，或主叫取消了邀请） | 否 |
| `accepted` | 有被叫接听了 | **是**（answer） |
| `hangup` | 正常挂断 | 否 |

### 错误码

| 错误场景 | 返回信息 |
|---|---|
| 未注册就操作 | `{ "error": "Register first" }` |
| **对方占线 (busy)** | `{ "error": "... already in a call" }` |
| reject 时没有 pending caller | `{ "error": "No pending invites to reject" }` |
| accept 指定的 username 不在 pending 列表中 | `{ "error": "Invite not found" }` |

### 1呼N 呼叫流程

```
[主叫]                              [被叫A]    [被叫B]    [被叫C]
   |                                     |           |           |
   |-- call(usernames=[A,B,C]) -->       |           |           |
   |   (plugin 同时转发 offer 给 A,B,C) |           |           |
   |                                     |           |           |
   |<-- calling (targets=[A,B,C]) --     |           |           |
   |                                     |           |           |
   |                          (被叫A接听) |           |           |
   |                          <-- accept --           |           |
   |<-- accepted (A) --             |                     |           |
   |                                     |           |           |
   |  (plugin 自动向 B,C 发        |           |           |
   |   "cancelled" 事件)            |           |           |
   |                          -- cancelled -->         |-- cancelled -->
   |                                     |           |           |
 ==== 主叫与A建立 P2P 媒体连接 ====
```

### JavaScript 关键代码片段

```javascript
// 发起 fanout 呼叫
async function placeFanoutCall(usernames) {
    var offer = await pc.createOffer();
    await pc.setLocalDescription(offer);
    pluginHandle.send({
        message: {
            request: "call",
            usernames: usernames       // 数组
        },
        jsep: pc.localDescription
    });
}

// 被叫端：接听 fanout 呼叫（需指定 caller 用户名）
async function acceptFanoutCall(callerUsername, offer) {
    await pc.setRemoteDescription(new RTCSessionDescription(offer));
    var answer = await pc.createAnswer();
    await pc.setLocalDescription(answer);
    pluginHandle.send({
        message: { request: "accept", username: callerUsername },
        jsep: pc.localDescription
    });
}

// 处理 cancelled / rejected 事件
function handlePluginEvent(result, jsep) {
    // ... 同 P2P 的事件处理 ...
    if (result.event === "cancelled") {
        console.log("邀请已取消:", result.reason);
        clearIncomingCallUI();
    } else if (result.event === "rejected") {
        console.log("被叫拒接:", result.reason);
        cleanupCall();
    }
}

// 被叫端拒接 fanout 呼叫（拒绝特定 caller 或全部）
function rejectCall(callerUsername) {
    var msg = { request: "reject" };
    if (callerUsername) msg.username = callerUsername;
    pluginHandle.send({ message: msg });
    hideIncomingCallUI();
}
```

---

## 插件 C

### 插件名

```
janus.plugin.n21_videocall
```

### 核心概念

- **队列**：多个主叫呼叫同一被叫时，主叫进入等待队列。
- **队列位置**：主叫可以查询自己在队列中的位置（`position`）。
- **拒接 (reject)**：被叫可发送 `reject` 请求，拒接队列中**特定**主叫（指定 `username`）或**全部**主叫。被拒接的 caller 收到 `"rejected"` 事件。
- **超时 (timeout)**：主叫在队列中等待超过 `wait_timeout`（默认 30 秒，可配置）会自动收到 `rejected` 事件（reason: `"Wait timeout"`），并从队列中移除。
- **占线检测 (busy)**：当用户已在通话中或已在某人的队列中时，再次 `call` 或被他人呼叫均返回 busy 错误。
- **被叫选择**：被叫通过 `queue` 事件获取队列列表，选择其中一个主叫并通过 `accept` 接听。

### 请求列表

| 请求 | 说明 | 是否需要 JSEP |
|---|---|---|
| `register` | 注册用户名 | 否 |
| `unregister` | 注销 | 否 |
| `list` | 获取在线用户列表 | 否 |
| `call` | 呼叫指定被叫（进入其队列） | **是**（SDP offer） |
| `accept` | 被叫接听队列中某个主叫 | **是**（SDP answer） |
| **`reject`** | **被叫拒接队列中的特定/全部主叫** | 否 |
| `set` | 重新协商 | 可选 |
| `trickle` | 发送 ICE candidate | 否 |
| `hangup` | 挂断（主叫退出队列 / 被叫挂断通话 / 拒接队列 caller） | 否 |

> **注意**：N21 插件中，`hangup` 和 `reject` 在功能上有重叠——被叫都可以用它们来清空队列。区别在于：
> - `reject`：语义明确为"拒接"，caller 收到 `"rejected"` 事件
> - `hangup`：在 RINGING/队列状态下使用时，caller 也收到 `"rejected"` 事件（v0.0.3 起）
> - 正常通话结束时的 hangup，对端仍收到 `"hangup"` 事件

### 服务端事件

| 事件 | 说明 | 附带 JSEP |
|---|---|---|
| `registered` | 注册成功 | 否 |
| `unregistered` | 注销成功 | 否 |
| `list` | 用户列表 | 否 |
| `calling` | 已进入对方队列 | 否（含 `position`, `queue_length`） |
| `queued` | 队列位置更新（主叫端） | 否（含 `position`, `queue_length`） |
| `queue` | 队列状态更新（被叫端） | 否（含 `callers` 数组） |
| `incomingcall` | 被叫收到呼叫（仍在队列中也会推送 offer） | **是**（SDP offer） |
| **`rejected`** | **被叫拒接 / 队列等待超时**（附 `reason`） | 否 |
| `accepted` | 呼叫被接听 | **是**（SDP answer） |
| `hangup` | 通话结束（正常挂断） | 否 |
| `trickle` | ICE candidate | 否 |

### 错误码

| 错误场景 | 返回信息 |
|---|---|
| 未注册就操作 | `{ "error": "Register first" }` |
| **对方占线 (busy)** | `{ "error": "... already in a call or in the queue" }` |
| reject 时队列为空 | `{ "error": "No queued callers to reject" }` |
| accept 时 username 不在队列中 | `{ "error": "Specified user is not in the queue" }` |

### N呼1 呼叫流程

```
[主叫1]  [主叫2]  [主叫3]           [被叫]
   |          |          |                    |
   |-- call -->|          |                    |
   |          |-- call -->|                    |
   |          |          |-- call ------------>|
   |          |          |                    |
   |<-- calling (pos=1) -                    |
   |          |<-- calling (pos=2) -           |
   |          |          |<-- calling (pos=3) --|
   |          |          |                    |
   |          |          |<-- queue ------------|
   |          |          |  (被叫看到队列：   |
   |          |          |   [{1:主叫1},{2:主叫2},{3:主叫3}])
   |          |          |                    |
   |          |          |<-- accept(主叫2) -->|
   |          |<== MEDIA (P2P) ====       |
   |<-- hangup (被叫接听了别人)          |
   |                    |<-- hangup (被叫接听了别人)|
   |          |          |                    |
=== 主叫2 与被叫通话中 ===
```

### JavaScript 关键代码片段

```javascript
// ========== 主叫端 ==========

// 呼叫（进入被叫的队列）
async function callCallee(calleeUsername) {
    var offer = await pc.createOffer();
    await pc.setLocalDescription(offer);
    pluginHandle.send({
        message: { request: "call", username: calleeUsername },
        jsep: pc.localDescription
    });
}

// 处理 "calling" / "queued" / "rejected" 事件（主叫端）
function handlePluginEvent(result, jsep) {
    if (result.event === "calling" || result.event === "queued") {
        console.log("队列位置:", result.position, "/", result.queue_length);
        updateQueuePositionUI(result.position, result.queue_length);
    } else if (result.event === "rejected") {
        // 被叫拒接或等待超时
        console.log("被拒接:", result.reason);
        cleanupCall();
    }
    // ... 其他事件 ...
}


// ========== 被叫端 ==========

// 获取队列列表（通过 list 或直接监听 queue 事件）
function handlePluginEvent(result, jsep) {
    if (result.event === "queue") {
        console.log("队列:", result.callers);
        renderQueueUI(result.callers);  // 渲染队列列表
    }
    if (result.event === "incomingcall") {
        // 有新主叫呼叫我（可能已经在队列中）
        pendingOffers[result.username] = jsep;
    }
}

// 从队列中选择一个主叫接听
async function acceptFromQueue(callerUsername) {
    var offer = pendingOffers[callerUsername];
    await pc.setRemoteDescription(new RTCSessionDescription(offer));
    var answer = await pc.createAnswer();
    await pc.setLocalDescription(answer);
    pluginHandle.send({
        message: { request: "accept", username: callerUsername },
        jsep: pc.localDescription
    });
}

// 拒接队列中的特定主叫（不传参数则拒接全部）
function rejectCaller(callerUsername) {
    var msg = { request: "reject" };
    if (callerUsername) msg.username = callerUsername;
    pluginHandle.send({ message: msg });
}
```

---

## WebRTC 通用代码

三个插件的 WebRTC 媒体处理代码**完全相同**，因为都是纯信令转发。

### 创建 PeerConnection 并绑定媒体

```javascript
var pc = null;
var localStream = null;
var remoteStream = null;
var pendingCandidates = [];

function createPeerConnection() {
    remoteStream = new MediaStream();
    pc = new RTCPeerConnection(iceServers ? { iceServers: iceServers } : {});

    // 发送 ICE candidate 给对端（通过插件转发）
    pc.onicecandidate = function (e) {
        if (e.candidate && pluginHandle) {
            pluginHandle.send({
                message: {
                    request: "trickle",
                    candidate: {
                        candidate: e.candidate.candidate,
                        sdpMid: e.candidate.sdpMid,
                        sdpMLineIndex: e.candidate.sdpMLineIndex
                    }
                }
            });
        }
    };

    // 收到对端媒体流
    pc.ontrack = function (e) {
        e.streams[0].getTracks().forEach(function (track) {
            remoteStream.addTrack(track);
        });
        $("#remotevideo").get(0).srcObject = remoteStream;
    };

    pc.onconnectionstatechange = function () {
        console.log("PC state:", pc.connectionState);
        if (pc.connectionState === "connected") {
            console.log("媒体连接已建立！");
        }
    };
}

// 将本地媒体流加入 PC
async function prepareMedia() {
    localStream = await navigator.mediaDevices.getUserMedia({
        audio: true,
        video: true
    });
    localStream.getTracks().forEach(function (track) {
        pc.addTrack(track, localStream);
    });
    $("#localvideo").get(0).srcObject = localStream;
}
```

### 处理远端 ICE Candidate

```javascript
function addRemoteCandidate(candidate) {
    if (!pc || !pc.remoteDescription) {
        // 还没设置远端描述，先缓存
        pendingCandidates.push(candidate);
        return;
    }
    pc.addIceCandidate(new RTCIceCandidate(candidate));
}

// 在 setRemoteDescription 之后 flush 缓存的 candidate
async function flushPendingCandidates() {
    while (pendingCandidates.length > 0) {
        await pc.addIceCandidate(new RTCIceCandidate(pendingCandidates.shift()));
    }
}
```

---

## Demo 页面

Janus 网关自带的 demo 页面位于 `html/demos/` 目录：

| 插件 | Demo HTML | Demo JS |
|---|---|---|
| P2P (`p2p_videocall`) | `p2p-videocall.html` | `p2p-videocall.js` |
| 1-to-N (`12n_videocall`) | `12n-videocall.html` | `12n-videocall.js` |
| N-to-1 (`n21_videocall`) | `n21-videocall.html` | `n21-videocall.js` |

### 使用方式

1. 编译并安装 Janus（确保三个插件已启用）
2. 启动 Janus 服务
3. 在浏览器中打开对应 demo 页面，例如：
   ```
   https://your-janus-server/demos/p2p-videocall.html
   ```
4. 点击 **Start**，输入用户名，点击 **Register**
5. 在另一个浏览器窗口中打开同一页面，用不同用户名注册
6. 从用户列表中选择对方，点击 **Call**

### 新增 Demo 说明

`12n-videocall.html` 和 `n21-videocall.html` 是本次新增的 demo 页面：

- **`12n` demo**：在用户列表中使用复选框选择多个被叫，点击 **Call Selected Users** 发起 fanout 呼叫。
- **`n21` demo**：主叫端显示队列位置；被叫端显示队列列表，可选择接听某个主叫。

> **注意**：如果菜单栏中没有对应链接，需要手动在 `html/demos/navbar.html` 中添加。

---

## 功能覆盖矩阵

以下是三个插件在 **reject（拒接）**、**busy（占线检测）**、**timeout（超时回收）** 三个核心功能上的完整对比：

### 三大核心功能

| 功能 | P2P (v0.0.4) | 12N (v0.0.3) | N21 (v0.0.3) |
|:---|:---:|:---:|:---:|
| **独立 `reject` 请求** | ✅ | ✅ | ✅ |
| **`"rejected"` 事件** | ✅ | ✅ | ✅ |
| **busy 占线检测** | ✅ call 时检测对方状态 | ✅ 已有通话返回 busy | ✅ 通话/队列中均 busy |
| **timeout 超时回收** | ✅ 60s ringing 自动拒接 | ✅ 60s per-invite ringing | ✅ 30s queue wait |

### reject 触发场景汇总

| 场景 | P2P | 12N | N21 |
|---|:---:|:---:|:---:|
| 被叫主动发送 `reject` 请求 | → `"rejected"` | → `"rejected"` | → `"rejected"` |
| 被叫在 RINGING 状态下发送 `hangup` | → `"rejected"` | → `"rejected"` | → `"rejected"` (队列拒接) |
| 响铃超时自动回收 | → `"rejected"` (60s) | → `"rejected"` (60s) | → `"rejected"` (30s 队列超时) |
| 正常通话结束后 `hangup` | → `"hangup"` | → `"hangup"` | → `"hangup"` |

### timeout 配置

| 插件 | 宏定义 / 配置项 | 默认值 | 说明 |
|---|---|---|---|
| P2P | `JANUS_P2P_VIDEOCALL_RINGING_TIMEOUT_SEC` | **60 秒** | 被叫未响应的 ringing 超时 |
| 12N | `JANUS_12N_VIDEOCALL_RINGING_TIMEOUT_SEC` | **60 秒** | 每个 invite 的响铃超时 |
| N21 | `JANUS_N21_VIDEOCALL_WAIT_TIMEOUT_SEC` | **30 秒** | 主叫在队列中的等待超时 |

### busy 检测逻辑

| 插件 | 检查条件 | 返回错误信息 |
|---|---|---|
| P2P |对方 `state != IDLE` | `"<username> already in a call"` |
| 12N | 用户已有 active peer 或 pending invites | `"Already in a call or have pending invitations"` |
| N21 | `active_peer != NULL \|\| queue_entry != NULL` | `"Already in a call or in the queue"` |
