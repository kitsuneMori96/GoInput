# GoInput

用 Blood 语言写的 MSI → Surface Go 键鼠转发：MSI 采集键鼠并经长连接发送，Surface Go 负责把事件注入本机。Surface Go 摆放在 MSI 屏幕**正下方**，两块屏幕像一台电脑的上下双屏：光标在哪个屏幕，键盘和鼠标就归谁（按光标确认归属）。

MSI 承担采集、批处理、重连、心跳与统计；Go 侧只做监听、校验、注入，保持单线程阻塞与极低占用（不装服务、不设自启动、不休眠保持，只在用户手动启动时运行）。

## 结构

- `protocol/`：纯 Blood 协议包（无 FFI、无能力）。8 字节帧头（len u16、kind u8、flags u8、seq u32）与 8 字节事件（kind u8、flags u8、a u16、b u16、r u16，小端）。
  - 帧类型：1 Hello、2 Welcome、3 Input、4 Ping、5 Pong、6 Bye、7 Focus、8 Leave。
  - 事件类型：1 KeyDown、2 KeyUp（a=扫描码，flags bit0=扩展键）、3 MouseAbs、4 MouseRel（a=dx，b=dy，i16）、5 ButtonDown、6 ButtonUp（a=按钮位）、7 Wheel（a=i16 增量，flags bit0=横向滚动）、8 Heartbeat。
  - v2 新增：`Focus`（flags：0 取消、1 进入 Go 顶部）携带归一化坐标 `Point { x, y }`（4 字节，0..65535）；`Leave` 同样携带 `Point`；横向滚轮通过 `EV_WHEEL` 的 flags bit0 表示。
- `agent/`：Go 端入口 `agent.main`，`agent/win/inject_win.c` 为 Win32 注入 shim。
  - 单线程阻塞 accept → recv；校验 Hello token 后回 Welcome（真实屏幕尺寸、DPI、会话号，PerMonitorV2 物理像素）。新版 sender 在 Hello 末尾附带 MSI 指针速度（`SPI_GETMOUSESPEED`，1..20），旧版无此字段也可连接。
  - `Focus(enter)`：在内存中把 Go 的指针速度临时设为 MSI 的滑块值（`SPI_SETMOUSESPEED`，`fWinIni=0` 不写注册表），再用 `SetCursorPos` 把 Go 光标放到顶部对应 x；`Focus(cancel)`/`Leave`/断线时释放所有按键/按钮、恢复 Go 指针速度原值，并把 Go 光标停到屏幕右下角，避免箭头一直悬在屏幕顶端，因此 Go 触控板/本地使用不受影响。
  - 滚轮：`SendInput` 的 `MOUSEEVENTF_WHEEL/HWHEEL` 使用有符号增量本身（±120 为一格），不是 `WM_MOUSEWHEEL` 的高字打包格式；一格在 Go 上与 MSI 一样滚动 3 行。
  - `Input`：每批只调用一次 `SendInput`；记录已按下的键和按钮。批次内相对位移把光标推到屏幕上沿（`y<=0` 且向上意图）时，自动释放按键并回 `Pong` + `Leave`（带归一化 x）。
  - 看门狗：socket `SO_RCVTIMEO=2.5s`，静默超时断开并释放全部输入；任何退出路径（Bye、断线、协议错误、看门狗）都会释放所有按键/按钮并取消 Focus。连接关闭后继续常驻等待下一次连接。
- `sender/`：MSI 端入口 `sender.main`，`sender/win/capture_win.c` 为 Win32 采集 shim，`sender/win.blood` 为绑定与纯函数辅助。
  - 隐藏顶层窗口 + 低级键盘/鼠标钩子（`WH_KEYBOARD_LL`、`WH_MOUSE_LL`）+ `RIDEV_INPUTSINK` 原始鼠标输入；钩子线程把事件压入 8192 槽无锁环形队列，Blood 主循环消费。
  - 两种模式：`LOCAL`（光标在 MSI，钩子放行，只保持心跳与检测底边）；`GO`（吞掉键鼠并转发，鼠标移动使用原始输入相对增量，不受钩子 `pt` 边界钳制）。
  - MSI 光标碰到底边并继续向下推 → 进入 Go 顶部（x 按比例映射），MSI 光标保持最后位置（底边，不跳到屏幕中央）；Go 顶部边缘向上推出时 agent 发 `Leave` → MSI 光标回到 MSI 底边对应 x。
  - 读取 MSI 指针速度（`SPI_GETMOUSESPEED`）并随 Hello 发送，让 Go 在 Focus 期间套用相同的 Windows 指针速度，实现与 MSI 一致的手感；离开 Go 后恢复 Go 原设置。
  - `Ctrl+Alt+F9` 强制回到 MSI（发送 `Focus cancel`，释放按键，光标落到底边中部）。
  - 批量策略：每 8ms 或遇到按键/按钮/滚轮立即 flush；连续 `MouseAbs` 合并，`MouseRel` 不合并；每帧最多 256 事件；空闲每 500ms 发 `Ping`；2.5s 无回包判定对端失联并回到 LOCAL；断线后按 1/2/5/10/30s 退避重连；重连期间丢弃陈旧输入事件。
  - `std.os.set_option` 开启 `TCP_NODELAY`，避免 8ms 小包被 Nagle/延迟 ACK 卡住。
- `scripts/build.ps1`：check / test / lint / build 任务。

## 构建

```powershell
pwsh -NoProfile -File scripts/build.ps1            # check + test + lint + build 到 build/
pwsh -NoProfile -File scripts/build.ps1 -Task test
```

脚本自动发现 Blood（`D:\soft\SDK\blood\bin\blood.exe`）与 Clang（`D:\soft\SDK\llvm_admin\LLVM\bin\clang.exe`），并默认设置 `BLOOD_CPU=generic`：Surface Go 的 4415Y 没有 AVX2，默认 x86-64-v3 产物会在 Go 上报 `0xC000001D` 非法指令退出。

## 使用

### Surface Go（被控端，手动启动）

1. 首次：复制 `goagent.exe` 到 Go 上任意固定目录（例如 `C:\Users\Administrator\GoInput\`），为其创建桌面快捷方式；在“系统属性 → 环境变量”里为用户变量添加 `GOINPUT_TOKEN=<token>`（或启动时加 `--token <token>`）。
2. 需要时双击桌面快捷方式启动；关闭窗口即停止。不要做成服务或开机自启。
3. 防火墙需允许 `goagent.exe` 监听 TCP 34567 与 UDP 34567（专用/公用网络均放行）。TCP 走后原来的连接/注入；UDP 只用于局域网发现应答（`New-NetFirewallRule -DisplayName 'GoInput Agent UDP' -Direction Inbound -Action Allow -Protocol UDP -LocalPort 34567 -Profile Any`）。
4. 可选参数：`--bind 0.0.0.0`、`--port 34567`、`--token <token>`、`--log`（打印 focus/leave/统计等低频日志）、`--once`（只服务一个连接）。

```powershell
goagent.exe --bind 0.0.0.0 --port 34567 --token <token>
```

### MSI（控制端）

1. 首次：为用户变量添加 `GOINPUT_TOKEN=<token>`（与 Go 一致），或每次用 `--token` 传入。
2. 启动 `build\gosender.exe`，默认按以下顺序找 Go：**上次连成功的地址（进程内缓存）→ 一次 UDP 局域网广播发现 → 固定候选** `192.168.144.137:34567`（局域网）、`100.78.178.26:34567`（tailnet 兜底）。发现流程是朝各网卡子网广播与 `255.255.255.255` 各发一条 `Discover`（带 16 字节随机 nonce），Go 上的 agent 单播回 `Announce`（`HMAC-SHA256(token, "goinput-announce-v1" || nonce)`），校验通过后拿应答源地址去连 TCP；token 不出 MSI，没有 token 的主机伪造不了应答。因此 Go 的局域网 IP 变化后无需改配置。广播过不了路由器/VLAN 或 UDP 被拦截时自动退回固定候选。地址可用 `--addr host:port[,host:port...]` 或环境变量 `GOINPUT_ADDR` 覆盖（`--addr` 优先）；显式指定地址时默认不发现，`--discover` 可强制同时发现，`--no-discover` 可关闭发现。在 MSI 上测试本机回环时显式加 `--addr 127.0.0.1:34567`。
3. 运行时：把鼠标推过 MSI 屏幕底边进入 Go；在 Go 上把鼠标推到屏幕上沿即回到 MSI；`Ctrl+Alt+F9` 随时强制回到 MSI。程序退出（含 `--seconds` 到时）时会自动取消 Focus 并把光标放回 MSI。

```powershell
gosender.exe                                   # 默认：上次成功地址 → UDP 局域网发现 → 固定候选（局域网 192.168.144.137、tailnet 100.78.178.26）；token 取自 GOINPUT_TOKEN
gosender.exe --addr 192.168.144.137:34567,100.78.178.26:34567 --token <token>   # 显式候选，不做发现
gosender.exe --addr 127.0.0.1:1 --discover --seconds 10    # 只用发现（测试/不想写死 IP）
gosender.exe --addr 127.0.0.1:34567 --token <token> --seconds 10
$env:GOINPUT_ADDR = '192.168.144.137:34567'    # 只走指定地址，或加 --discover 配合发现
```

### 安全与网络

- 直连 TCP，8 字节帧头 + 32 字节 token 校验（不匹配直接断开）；连接顺序为上次成功地址、UDP 局域网发现、固定候选（`192.168.144.137:34567` 局域网、`100.78.178.26:34567` tailnet 兜底），全部失败才退避重试（可用 `--addr` / `GOINPUT_ADDR` 改候选，逗号分隔）。
- 局域网发现走 UDP 34567：数据报就是协议帧头 + 负载（`kind=9` Discover: `u16 版本 + 16 字节 nonce`；`kind=10` Announce: `u16 版本 + 32 字节 HMAC-SHA256`），agent 端由独立 UDP 线程应答，无状态、不改变单客户端 TCP 会话模型；token 不参与明文传输。
- token 通过环境变量或命令行传入，不写进仓库或构建产物。

## 测试

- `blood test`：协议 v2、sender 辅助函数共 27 项单元测试（含 Hello 可选指针速度、滚轮、重连退避、地址候选拆分、`--seconds` 剩余时间不做无符号下溢、Discover/Announce 帧与 HMAC 校验、广播地址计算）。
- 本机回环：agent 127.0.0.1:34570 + sender/probe，验证握手、Focus/Pong、Shift 注入、相对移动、顶部 Leave、静默 2.5s 看门狗断开。
- 指针速度同步：本机用 Hello 附带 speed=9 + Focus，读回 `SPI_GETMOUSESPEED` 为 9、注册表仍为 6；Focus cancel 后恢复 6。
- 滚轮注入：本机 WinForms 多行文本框接真实 agent，单格 `-120` 向下精确滚动 3 行、`+120` 向上回滚 3 行（与 MSI 的 WheelScrollLines=3 一致）。
- 地址候选实测（Go 的 Tailscale 已关闭、局域网可达）：默认参数直接连上 `192.168.144.137:34567`；`--addr 127.0.0.1:1,192.168.144.137:34567` 跳过失败项后连上局域网；全部失败时按退避重试并在 `--seconds` 到时退出；`GOINPUT_ADDR` 生效且被 `--addr` 覆盖。
- UDP 局域网发现实测（2026-12-28，Go 的 Tailscale 关闭、新 agent 含 UDP 应答同端口 34567）：本机回环 `--addr 127.0.0.1:1 --discover` 与默认参数均经广播找到本机 agent 并连上；部署到 Go 后 MSI 端 `--addr 127.0.0.1:1 --discover --seconds 3` 只靠一次广播就发现 `192.168.144.137:34567` 并连上（Go 日志 `discover: answered 192.168.144.216:...`），`--no-discover` 时不发发现包、仅按给定地址重试。
- 跨机自动化：goagent 部署到 Surface Go（真实屏幕 1800×1200、DPI 144），脚本探测 Focus/注入/Leave 正常；合成鼠标经真实 sender 钩子推过 MSI 底边进入 Go（MSI 光标保持在底边 960,1079，不再跳到屏幕中央），向上推出后收到 Leave，MSI 光标落回底边对应 x；Go 光标在 Focus 期间位于顶边，Leave 后停到右下角（实测 1199,799，逻辑分辨率 1200×800）。

第一轮实测（2026-12-28）：局域网直连 RTT 均值约 6.6ms，tailnet 约 7.7ms；Go 端常驻 RSS 约 3.5–5MB、3 线程、空闲 CPU≈0。
