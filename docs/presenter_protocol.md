# Metalio Presenter 副屏协议（v1）

Metalio 墨水屏「遥控器」应用作为 BLE HID 外设连接 Mac（键盘 + 相对指针 + 消费类，用于翻页、黑屏、开始 / 退出放映、触控板）。
同一条 BLE 连接、同一份绑定上，设备另外提供自定义 GATT 服务「Metalio Presenter」，供 Mac 伴侣程序把演讲者视图
（页码、下一页预览、备注、口播稿、计时）推到设备上。HID 仍是翻页的主通道：伴侣程序不在线时设备照样能翻页。

设备端实现：`main/business/remote/remote_service.cc`（GATT 与收发）、`remote_proto.cc`（分片与位图）、
`remote_presenter_json.cc`（JSON），单测 `tools/tests/remote/run.sh`。

## 1. 连接与安全

- 设备广播名「Metalio 遥控器」（以「Metalio」开头），外观 0x03C0（Generic HID）；广播包里带 HID 服务 UUID 0x1812
  与 Presenter 服务 UUID（128 位，见下），供网页蓝牙 `requestDevice` 按服务或名称前缀过滤；设备名在扫描响应里。用的是由蓝牙 MAC 派生的
  **静态随机地址**（每台设备固定），与 Muse 配对用的公共地址不同。
- 设备信息服务的 PnP ID 用 Apple 有线 ANSI 键盘的身份（USB-IF 05AC:0220），HID 国家码 33（美国），
  macOS 因此不弹「键盘设置助理」；理由与副作用见 `remote_proto.h`。改过身份的固件需要在 Mac 上「忘记此设备」后重新配对。
- 第一次使用（或在设备上「设置 → 配对新设备」）时设备可被发现 3 分钟；在 Mac「系统设置 → 蓝牙」里连接即完成配对
  （Just Works，LE 安全连接，绑定）。之后设备只做「可连接、不可发现」的广播，Mac 会自动回连。
- Presenter 服务的特征都**要求加密**（已绑定）才能读写。伴侣程序应通过 CoreBluetooth `retrieveConnectedPeripherals(withServices:)`
  找到已被系统连接的设备（HID 连接由 macOS 持有），再 `connect` 一次拿到 GATT 访问。
- 设备的 ATT MTU 首选 256（帧最大 MTU-3 = 253 字节）。浏览器（Web Bluetooth）可能停在默认 MTU 23：
  收到 HELLO_ACK 前请用 ≤20 字节的帧（6 字节头 + 14 字节载荷），之后按 HELLO_ACK.mtu − 3 分片。
  设备对分片大小没有下限要求（一张图拆成上千帧也能重组，单条消息上限 64 KB），回发的 HELLO_ACK / CMD
  也按设备当前 MTU − 3 用同样帧格式分片发通知。
- 加密只要求「已加密」，不要求 MITM 认证（HID 绑定本身就是 Just Works）：已绑定 Mac 上的 Chrome 复用系统已有
  的加密链路，不会触发额外配对。Chrome 屏蔽 HID 服务 0x1812，网页只能访问 Presenter 服务，属正常。
- 网页与伴侣程序同时在线：设备以**最后收到 HELLO 的来源**为准。注意设备同时只接受一条 BLE 连接，
  同一台 Mac 上的网页与伴侣程序共用这条链路与同一个 RX 特征，设备无法区分写入来自哪一方；
  两方若同时推同类消息，分片会互相打断（设备按「同类新 msg_id 丢弃旧的」处理）。所以网页已连接
  （`web_linked`）时伴侣程序必须停止推送（规范 D 节）。

## 2. GATT

| 项 | UUID | 属性 |
| --- | --- | --- |
| 服务 Metalio Presenter | `6d6c0001-6d65-7461-6c69-6f2d70726573` | |
| RX（Mac→设备） | `6d6c0002-6d65-7461-6c69-6f2d70726573` | Write Without Response、Write（需加密） |
| TX（设备→Mac） | `6d6c0003-6d65-7461-6c69-6f2d70726573` | Notify（需加密链路） |

**Mac 连上后先订阅 TX 通知，再发 HELLO**（设备只在 TX 已订阅时回 HELLO_ACK）。

## 3. 帧格式

每次写入 / 每条通知是一个分片，长度 ≤ ATT MTU − 3：

```
u8  type
u8  msg_id      循环自增（每种 type 各自计数即可）
u16 index       分片序号，从 0 开始，小端
u16 count       总分片数，小端（≥1）
... payload     本分片负载
```

- 设备按 type 分槽重组：每种 type 同时只有一条进行中的消息；**同类新 msg_id 的第 0 片到来时丢弃旧的未完成消息**。
- 分片须按 index 顺序依次到达（BLE 单连接上写入有序）；乱序、缺片、count 不一致时整条丢弃，等下一条。
- 单条消息重组后上限 64 KB。空负载也要发 1 个分片（count=1）。

## 4. 消息

### Mac → 设备

| type | 名称 | 负载 |
| --- | --- | --- |
| 0x01 | STATE | UTF-8 JSON，见下 |
| 0x02 | CURR_IMG | 当前页小图：位图格式见下 |
| 0x03 | NEXT_IMG | 下一页缩略图：位图格式见下 |
| 0x04 | HELLO | `{"ver":1,"name":"主机名"}` |

STATE（字段都可缺省；类型不符的字段被忽略）：

```json
{
  "app": "keynote|powerpoint|other",
  "source": "keynote|powerpoint|reveal|slidev|marp|html|script",
  "playing": true,
  "slide": 3,
  "total": 20,
  "title": "当前页标题",
  "next_title": "下一页标题",
  "notes": "演讲者备注全文（≤4KB）",
  "script": "当前页口播稿全文（≤6KB，超长由 Mac 截断）",
  "started_at": 1765600000,
  "countdown_s": 1200
}
```

- `slide` 从 1 开始；0 / 缺省表示未知。`started_at` 为开始放映的 Unix 秒，0 表示未知。
- `script` 与 `notes` 并存；副屏同时显示下一页缩略图与口播稿，没有 `script` 时口播区显示 `notes`。
- `countdown_s`：Mac 侧设定的演讲总时长（0 = 不倒计时）。**设备本地设置优先**：设备上设了倒计时就用设备的。
- 设备对内容相同的 STATE 不重画；Mac 可以随时重发完整 STATE（例如每次翻页）。
- 设备上的字符串上限：notes / script 各 8 KB、title / next_title 各 256 字节（按 UTF-8 字符边界截断）。

位图（CURR_IMG / NEXT_IMG）：

```
u16 w (LE), u16 h (LE)
1bpp 位图：行优先，每行按字节对齐（stride = ceil(w/8)），MSB 在左，1 = 黑、0 = 白
```

- w = h = 0 表示「无图」（下一页框里显示「下一页：标题」大字占位）。
- 尺寸由设备在 HELLO_ACK 里给出，Mac 侧按该尺寸缩放并抖动；超过该尺寸的图被丢弃。
- 当前固件：当前页小图 256×144，下一页缩略图 576×324（16:9，约 23 KB / 张）。

### 设备 → Mac

| type | 名称 | 负载 |
| --- | --- | --- |
| 0x81 | CMD | JSON：`{"cmd":"next|prev|start|stop|black"}`、`{"cmd":"goto","slide":n}`、`{"cmd":"countdown","seconds":n}` |
| 0x84 | HELLO_ACK | `{"ver":1,"thumb_w":256,"thumb_h":144,"next_w":576,"next_h":324,"mtu":N}` |

- 设备页面上的翻页 / 黑屏 / 开始 / 退出按钮只发 HID 键（伴侣在线时也不重复发 CMD），Mac 端照常从 Keynote /
  PowerPoint / 浏览器读取翻页后的状态再推 STATE 即可。
- `countdown`：用户在设备上改了倒计时（含设为 0 = 关）时发送；HELLO 后若设备已设倒计时也会发一次。
- `mtu` 是设备侧当前 ATT MTU，Mac 可据此定分片大小（帧 ≤ mtu − 3）。

## 5. 设备端行为摘要

- 伴侣程序连上（收到 HELLO）时，遥控器页面自动切到副屏；用户切回遥控视图后本次连接不再强切。
- 副屏方向在遥控器「设置」里选：自动（按重力，横屏优先）/ 竖屏 / 横屏，两种方向各自排版。
- 设备丢弃整条消息（缺片、乱序、超长、被同类新消息顶掉）时打限频日志
  `operation=presenter_rx result=dropped type=.. reason=.. idx=.. count=..`；收齐图片时打
  `operation=image type=curr|next w=.. h=.. bytes=..`。
- 计时：开始放映（STATE `playing` 变为 true、给了 `started_at`，或在设备上点「开始放映」/ 点计时）起算；
  倒计时剩 5 分钟、剩 1 分钟、超时各振动提醒一次；超时后计时显示「+mm:ss」并反显。墨水屏上计时 30 秒刷新一次
  （最后一分钟 5 秒一次）。
- 口播稿超过一屏时：上下滑动或点屏幕下半区 / 上半区翻屏；音量键与翻页按钮仍然翻幻灯片，翻页后稿子回到顶部。

## 6. HID 按键预设（设备上「设置」里切换，持久化）

| 动作 | Keynote | PowerPoint | 通用 |
| --- | --- | --- | --- |
| 下一页 | → | → | PageDown |
| 上一页 | ← | ← | PageUp |
| 黑屏 | B | B | B |
| 开始放映 | ⌥⌘P | ⇧⌘↩（从头放映） | ⌘↩ |
| 退出放映 | Esc | Esc | Esc |
