# GoInput

用 Blood 语言编写的 Windows 双机键鼠共享工具：一台电脑（发送端，sender）采集键盘和鼠标，经一条直连 TCP 长连接发给另一台电脑（接收端，agent），由接收端注入本机。

接收端屏幕可以摆在发送端屏幕**右侧**，两块屏幕像一台电脑的左右拼接屏：光标在哪块屏幕上，键盘和鼠标就归哪台电脑。把光标推过发送端屏幕右边缘即可进入接收端屏幕；在接收端屏幕把光标推过屏幕左边缘即可回到发送端。

- 发送端：低级键鼠钩子 + Raw Input 采集，批量转发；按发送端鼠标设置复现 Windows 指针加速（提高指针精确度、速度滑块、DPI 缩放与亚像素余量），维护跨屏权威光标位置并以绝对坐标驱动接收端指针，支持滚轮与横向滚轮、断线重连、局域网自动发现。
- 接收端：监听、token 校验、`SendInput` 批量注入；不安装服务、不设开机自启、不做休眠保持，由用户手动启动和关闭；默认单线程、常驻低占用，断开连接后继续等待下一次连接。

## 目录结构

- `protocol/`：纯 Blood 协议包（无 FFI、无能力），另有单元测试。
  - 帧头 8 字节：`len u16, kind u8, flags u8, seq u32`（小端）。
  - 事件 8 字节：`kind u8, flags u8, a u16, b u16, r u16`。
  - 帧类型：1 Hello、2 Welcome、3 Input、4 Ping、5 Pong、6 Bye、7 Focus、8 Leave；局域网发现另用 UDP 数据报：9 Discover、10 Announce。
  - 事件类型：1 KeyDown、2 KeyUp（a=扫描码，flags bit0=扩展键）、3 MouseAbs、4 MouseRel（a=dx，b=dy，i16）、5 ButtonDown、6 ButtonUp（a=按钮位）、7 Wheel（a=i16 增量，flags bit0=横向滚动）、8 Heartbeat。
  - `Focus`（flags：0 取消、1 从接收端左边缘进入）携带归一化坐标 `Point { x, y }`（4 字节，0..65535）：进入时 `{ x: 0, y }` 为发送端右边缘的归一化高度。`Leave`（kind=8）保留在协议中，v3 接收端不再发送。
- `agent/`：接收端入口 `agent.main`；`agent/win/inject_win.c` 为 Win32 注入 shim，`agent/win/discover_win.c` 为局域网发现应答线程，`agent/tests.blood` 为参数与解码单测。
  - 单线程阻塞 accept → recv，同一时间只服务一个连接。校验 Hello 的 token 后回 Welcome（屏幕物理像素尺寸、DPI、会话号；PerMonitorV2）。
  - Focus(enter)：把接收端光标放到左边缘对应 y；进入后由发送端发来的绝对坐标驱动。
  - Focus(cancel) / 断线 / 看门狗 / 退出：释放所有已按下的键和按钮，并把接收端光标停到屏幕右下角。
  - Input：每批只调用一次 `SendInput`；鼠标移动由发送端发送绝对坐标（`MouseAbs`，归一化 0..65535），不依赖接收端指针速度或系统加速；接收端只负责渲染，不再根据光标是否碰到左边缘推断 `Leave`。滚轮使用有符号增量本身（±120 为一格），横向滚轮同理。
  - 看门狗：socket `SO_RCVTIMEO=2.5s`，静默超时即断开并释放输入。
  - 局域网发现：同一端口号（默认 UDP 34567）上由后台线程应答 `Discover`，返回 `Announce`；无状态，不影响 TCP 会话。
- `sender/`：发送端入口 `sender.main`；`sender/win/capture_win.c` 为 Win32 采集 shim，`sender/win.blood` 为绑定与纯函数辅助，`sender/win_tests.blood` 为发送端单测。
  - 隐藏顶层窗口 + 低级键盘/鼠标钩子（`WH_KEYBOARD_LL`、`WH_MOUSE_LL`）+ `RIDEV_INPUTSINK` 原始鼠标输入；钩子线程写入 8192 槽环形队列，主循环消费。
  - 两种模式：`LOCAL`（光标在发送端，钩子放行，只保持心跳并检测右边缘）；`GO`（吞掉键鼠并转发，鼠标移动用 Raw Input 相对增量）。
  - 发送端对每个 Raw Input 报告套用 Windows 指针 ballistics（`SPI_GETMOUSESPEED` 滑块、`SPI_GETMOUSE`/注册表 `MouseSpeed` 的“提高指针精确度”开关、系统 DPI 缩放、默认 SmoothMouse 曲线、加速跨段平均与按轴亚像素余量），再把整数像素增量积分成接收端坐标系内的定点位置，换算成归一化绝对坐标发送。开启加速时快速移动按 Windows 曲线提速；关闭加速时按滑块系数 × 显示缩放线性移动。接收端不再自行累积相对位移，轨迹与合包/网络节奏解耦。
  - 发送端光标碰到右边缘并继续向右推 → 进入接收端左边缘（y 按比例映射）；发送端积分后的逻辑坐标向左越过接收端左边界时，由发送端发 `Focus(cancel)` 并把自己的光标放回右边缘对应 y，接收端光标停到右下角。是否离开完全由发送端权威坐标决定，不再依赖接收端实际光标位置。
  - Hello 末尾仍附带发送端指针速度（`SPI_GETMOUSESPEED`）以兼容旧格式和日志；v3 的绝对坐标由发送端按本机鼠标设置积分，不受接收端指针速度或加速设置影响。
  - `Ctrl+Alt+F9` 强制回到发送端。程序退出（含 `--seconds` 到时）会自动取消 Focus 并把光标放回。
  - 批量策略：每 8ms 或遇到按键/按钮/滚轮立即 flush；连续 `MouseAbs` 合并，`MouseRel` 不合并；每帧最多 256 个事件；空闲每 500ms 发 `Ping`；2.5s 无回包判定失联并回到 LOCAL；断线后按 1/2/5/10/30s 退避重连；重连期间丢弃陈旧输入。
- `scripts/build.ps1`：统一开发入口（环境准备、check / test / lint / build / e2e 任务与耗时汇总）。
- `scripts/smoke.ps1`：本机回环冒烟，用构建产物在随机端口验证真实两端握手、心跳与优雅退出。
- `blood-lint.json`、`.editorconfig` 与各目录 `AGENTS.md`：lint 配置、格式约定与开发说明。

## 构建

```powershell
pwsh -NoProfile -File scripts/build.ps1                       # check + test + lint + build + 回环冒烟
pwsh -NoProfile -File scripts/build.ps1 -Task check
pwsh -NoProfile -File scripts/build.ps1 -Task test
pwsh -NoProfile -File scripts/build.ps1 -Task test -TestFilter ballistics
pwsh -NoProfile -File scripts/build.ps1 -Task lint
pwsh -NoProfile -File scripts/build.ps1 -Task build
pwsh -NoProfile -File scripts/build.ps1 -Task e2e             # build + 回环冒烟
pwsh -NoProfile -File scripts/build.ps1 -Task build -OutDir $env:TEMP\goinput-build
```

脚本按 `$env:BLOOD_EXE`、PATH、常见安装目录的顺序查找 Blood（需 0.0.25），按 `$env:BLOOD_CC`、PATH 的顺序查找 Clang，并准备 MSVC 环境；也可用 `-Blood` / `-OutDir` 参数指定。默认设置 `BLOOD_CPU=generic`，产物是 x86-64 基线指令集，兼容没有 AVX2 的较旧 CPU。

产物：`build\goagent.exe`（接收端）与 `build\gosender.exe`（发送端）。若目标文件正被运行中的进程占用，构建会在开始前明确报错；此时先停掉对应进程，或用 `-OutDir` 输出到临时目录。回环冒烟用 `--paused` 启动发送端，不会接管当前桌面鼠标，临时日志写在 `%TEMP%\opencode` 并在结束后清理。

## 使用

### 接收端（agent）

1. 把 `goagent.exe` 放到接收端任意固定目录。为用户变量配置 `GOINPUT_TOKEN=<token>`（两端必须一致，至少 8 个字符），或启动时加 `--token <token>`。
2. 需要时手动启动，关闭进程即停止；不需要做成服务或开机自启。
3. 防火墙放行入站 **TCP 34567 与 UDP 34567**（专用/公用网络按需）。TCP 用于连接与注入；UDP 仅用于局域网自动发现应答。

```powershell
goagent.exe --bind 0.0.0.0 --port 34567 --token <token>
```

| 参数 | 说明 |
| --- | --- |
| `--bind <ip>` | 监听地址，默认 `0.0.0.0` |
| `--port <n>` | 监听端口，默认 `34567`（TCP 与 UDP 同号） |
| `--token <token>` | 共享 token；默认读取环境变量 `GOINPUT_TOKEN` |
| `--log` | 打印 hello / focus / 断开统计 / 发现应答等低频日志 |
| `--once` | 只服务一个连接后退出（测试用） |

示例防火墙规则（管理员 PowerShell）：

```powershell
New-NetFirewallRule -DisplayName 'GoInput Agent UDP' -Direction Inbound -Action Allow -Protocol UDP -LocalPort 34567 -Profile Any
```

### 发送端（sender）

为用户变量配置 `GOINPUT_TOKEN=<token>`（与接收端一致），或每次用 `--token` 传入，然后启动 `goagent` 对应的 `gosender.exe`：

```powershell
gosender.exe
```

默认按以下顺序寻找接收端，先连上的生效：

1. **上次连成功的地址**（进程内缓存，断线重连时直接复用）；
2. **UDP 自动发现**：向各网卡所在子网的广播地址和 `255.255.255.255` 各发一条 `Discover`（带 16 字节随机 nonce）；若本机已连接 Tailscale，还会向每个可达的 tailnet 对端地址（`100.x`）单播同一条 `Discover`（Tailscale 只转发单播、不转发广播，因此不能靠广播跨 tailnet 发现）。接收端回 `Announce`，校验 HMAC 通过后拿应答的源地址去连 TCP；
3. **显式配置的固定候选**（`--addr` / `GOINPUT_ADDR`，逗号分隔，按顺序尝试）。

因此同一局域网或同一 tailnet 内接收端的 IP 变化后无需改配置，两端不在同一网段但都装了 Tailscale 时也能直接发现。广播无法跨路由器/VLAN，或被网络策略/防火墙拦截，且两端也不在同一 tailnet 时，请通过 `--addr` / `GOINPUT_ADDR` 指定地址。

```powershell
# 默认：缓存地址 -> 局域网发现；token 取自 GOINPUT_TOKEN
gosender.exe

# 固定候选（显式指定时默认不再广播发现，按顺序尝试）
gosender.exe --addr 192.0.2.10:34567,198.51.100.10:34567 --token <token>

# 只用自动发现（不写死地址）
gosender.exe --addr 127.0.0.1:1 --discover --seconds 10

# 本机回环测试
gosender.exe --addr 127.0.0.1:34567 --token <token> --seconds 10

# 环境变量形式（--addr 优先于 GOINPUT_ADDR）
$env:GOINPUT_ADDR = '192.0.2.10:34567'
```

| 参数 | 说明 |
| --- | --- |
| `--addr host:port[,host:port...]` | 固定候选地址列表；设置后默认关闭自动发现 |
| `--token <token>` | 共享 token；默认读取 `GOINPUT_TOKEN` |
| `--seconds <n>` | 运行 n 秒后有序退出（取消 Focus、发 Bye），0 为一直运行 |
| `--discover` | 即使指定了 `--addr` 也执行局域网自动发现（先缓存、再发现、再固定候选） |
| `--no-discover` | 关闭自动发现（默认在未指定地址时开启） |
| `--paused` | 启动时即处于暂停状态（不接管发送端键鼠），在控制台按回车或输入 `resume` 恢复 |
| `--help` | 打印用法 |

运行时：把鼠标推过发送端屏幕右边缘进入接收端屏幕；在接收端屏幕把鼠标推过屏幕左边缘回到发送端；`Ctrl+Alt+F9` 随时强制回到发送端。

### 运行时控制（发送端控制台）

`gosender.exe` 在前台终端运行时，可直接在它的控制台窗口输入命令（大小写均可；空行也行）：

| 输入 | 作用 |
| --- | --- |
| 直接回车 / `toggle` | 暂停与恢复之间切换（最省事的方式） |
| `pause`（`off`/`stop`） | 暂停转发：忽略右边缘进入，不再进入接收端屏幕；若当前正在接收端屏幕，立即发 `Focus(cancel)`、清空待发批次并切回本机，发送端键鼠立刻可用 |
| `resume`（`on`/`start`） | 恢复转发 |
| `status`（`s`） | 打印是否暂停、当前处于 LOCAL 还是 GO（未连接时为 DISCONNECTED）以及帧/事件计数 |
| `quit`（`exit`/`q`） | 有序退出：若在接收端屏幕先取消 Focus 并放回光标，再发 Bye、卸载钩子 |
| `help` | 打印命令列表 |

- 暂停状态在断线重连期间保持，且暂停时仍保持 TCP 连接与心跳，`resume` 后立即恢复，无需重启进程。
- 适合在发送端通过 SSH 对接收端做 UI 自动化测试时使用：先暂停发送端转发，测试期间即使鼠标碰到屏幕右边缘也不会接管键鼠；测试结束后回车恢复。
- 处于 GO（光标在接收端屏幕）时发送端键盘被转发到接收端，想输入控制台命令先用 `Ctrl+Alt+F9` 回到本机。
- 若 stdin 不可用（如被重定向到 NUL 或无控制台启动），程序行为与之前完全一致，只是无法交互。

## 协议与自动发现

- 所有帧小端序。当前协议版本为 v3（发送端权威光标 + `MouseAbs` 绝对坐标）。Hello 负载为 `u16 协议版本 + token 文本`，可附带末尾 `u16` 指针速度（仅供日志与兼容）；token 不匹配或协议版本不一致直接断开。Welcome 为屏幕宽、高、DPI、会话号（各 u16）。
- 发现数据报就是“帧头 + 负载”：
  - `Discover`（kind=9）：`u16 协议版本 + 16 字节随机 nonce`（共 26 字节）。
  - `Announce`（kind=10）：`u16 协议版本 + 32 字节 HMAC-SHA256`（共 42 字节）；HMAC 的密钥是共享 token，消息为 `"goinput-announce-v1" || nonce`。
- token 本身不会出现在发现报文里；没有 token 的主机无法伪造有效 `Announce`，随机 nonce 使用户无法重放旧应答。发现只用于获知地址，随后仍要经过正常的 TCP Hello/token 校验。
- 发送端会记住本次运行中最后连成功的地址，稳定状态下重连不额外发广播；只有该地址连不上时才重新发现。发现目标包含本机各网卡的子网广播地址、`255.255.255.255`，以及 Tailscale 路由表中的对端 `100.x` 单播地址；接收端 UDP 应答绑定 `0.0.0.0`，两类请求都会回应。

## 安全说明

- token 通过环境变量或命令行传入，不写进仓库或构建产物；两端必须一致，建议使用 32 位随机字符。
- 连接为明文 TCP：token 以挑战应答之外的方式随 Hello 发送，请仅在可信局域网或加密隧道（如 Tailscale/WireGuard）中使用。
- 发现应答只证明对方持有 token，不会授予任何控制权；真正的输入注入仍受单客户端连接与 token 校验保护。

## 测试

```powershell
pwsh -NoProfile -File scripts/build.ps1 -Task test
pwsh -NoProfile -File scripts/build.ps1 -Task test -TestFilter ballistics
pwsh -NoProfile -File scripts/build.ps1 -Task e2e
```

当前 38 项单元测试覆盖：协议 v3 编解码（帧头、事件、Input 合并、Welcome、Focus/Leave、指针速度可选字段、滚轮与横向滚轮）、发现帧与 HMAC 校验；发送端辅助函数（重连退避、地址候选拆分、广播地址计算、`--seconds` 剩余时间计算、暂停/已聚焦时禁止再次进入接收端、指针速度滑块系数、Windows ballistics 曲线/缩放/余量/跨段平均与定点/归一化坐标换算）；接收端参数解析（默认值、命令行覆盖、非法/缺值参数）与帧/Point 解码容错。

`-Task all` 与 `-Task e2e` 会自动运行回环冒烟：`scripts/smoke.ps1` 在 `127.0.0.1` 的随机空闲端口起 `goagent --once` 与 `gosender --paused --seconds 2`，校验握手几何、空核心跳 Pong 应答、按 `--seconds` 有序退出以及接收端干净收尾。也可以手动回环验证：

```powershell
goagent.exe --bind 127.0.0.1 --port 34570 --token <token>
gosender.exe --addr 127.0.0.1:34570 --token <token> --seconds 10
```
