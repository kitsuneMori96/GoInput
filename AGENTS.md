# GoInput 开发约定

Blood workspace（`workspace.blood` 列出 `protocol`、`agent`、`sender`），面向 Windows 双机键鼠共享。

## 目录与职责

- `protocol/`：纯 Blood 协议包（无 FFI、无能力），帧/事件/发现编解码与单元测试 `wire_tests.blood`。
- `sender/`：发送端。`main.blood` 负责连接、会话、控制台与转发循环；`win.blood` 是 Win32 绑定、纯函数辅助与 ballistics；`win/*.c` 是钩子/Raw Input/发现 shim；`win_tests.blood` 覆盖纯函数。
- `agent/`：接收端。`main.blood` 单线程 accept/recv/注入与参数解析；`win/*.c` 是 `SendInput` 注入与 UDP 发现应答；`tests.blood` 覆盖参数与解码。
- `scripts/build.ps1`：统一开发入口（环境准备 + 任务调度 + 计时）。
- `scripts/smoke.ps1`：本机回环冒烟（真实 `goagent.exe` + `gosender.exe`，`--paused` 不接管桌面）。
- `blood-lint.json`：目前仅豁免 `eager_front_compact`（`protocol.consume_frame` 按帧丢弃；若改成偏移游标解析，应删除该豁免）。

## 日常命令

```powershell
pwsh -NoProfile -File scripts/build.ps1                       # check + test + lint + build + smoke
pwsh -NoProfile -File scripts/build.ps1 -Task check
pwsh -NoProfile -File scripts/build.ps1 -Task test
pwsh -NoProfile -File scripts/build.ps1 -Task test -TestFilter ballistics
pwsh -NoProfile -File scripts/build.ps1 -Task lint
pwsh -NoProfile -File scripts/build.ps1 -Task build
pwsh -NoProfile -File scripts/build.ps1 -Task e2e
pwsh -NoProfile -File scripts/build.ps1 -Task build -OutDir $env:TEMP\opencode\gi-build
```

- `build\gosender.exe` / `build\goagent.exe` 正在运行时无法覆盖；脚本会在构建前报错并提示停进程或换 `-OutDir`。
- 默认设置 `BLOOD_CPU=generic`：Surface Go（Kaby Lake-Y）没有 AVX2，去掉会以 0xC000001D 崩溃。
- 单跑 Blood 时先按 `scripts/build.ps1` 的方式设置 `PATH`/`BLOOD_CC`/MSVC 环境，再在仓库根目录执行 `blood check` / `blood test` / `blood build`。

## 改代码前必须守住的不变量

- **协议兼容**：帧头/事件/Point/Hello/Welcome/Focus/发现报文格式是公开契约；改 `protocol/wire.blood` 必须同步 `wire_tests.blood`、`PROTOCOL_VERSION`、README 协议章节和两端调用点，版本不一致直接拒绝。
- **发送端是光标唯一权威**：进入 Go 时 `gx = 0`，按 ballistics 积分 `MouseAbs` 归一化坐标；`gx < 0` 才由发送端发 `Focus(cancel)` 并 `enter_local`。接收端只渲染绝对坐标，不再根据光标碰边推断 `Leave`。
- **ballistics 是行为语义，不是调参旋钮**：曲线、跨段平均、按轴截断余量、EPP 开关、DPI/滑块缩放必须与 Windows 默认行为一致；改动要补 `win_tests.blood` 并做真机手感验证。
- **时序语义稳定**：8ms 合包、按键/按钮/滚轮立即 flush、每帧最多 256 事件、空闲 500ms Ping、2.5s 看门狗、断线退避 1/2/5/10/30s。没有实测数据不要调这些参数（历史上调整合包/唤醒/Pong 节奏引入过误 Leave 与低帧率回归）。
- **接收端极简**：单线程单客户端、无常驻日志/服务/自启/休眠保持；Focus(cancel)、断线、看门狗、退出都必须释放所有按键/按钮并把光标停到右下角；正在 Go 时 `MouseAbs x=0` 只回 Pong，不触发 Leave。
- **安全**：token 只从环境变量/参数读取，不进仓库、构建产物或发现报文；发现应答用 HMAC 绑定随机 nonce；测试用临时随机 token。

## 测试与提交

- 新逻辑优先写成纯函数放进现有可测文件（`protocol/wire_tests.blood`、`sender/win_tests.blood`、`agent/tests.blood`），避免测试依赖真实键鼠或固定网络地址。
- 提交前至少跑一次 `pwsh -NoProfile -File scripts/build.ps1`；改了协议/发送端/接收端核心行为时再跑 `-Task e2e`。
- 提交信息用中文 conventional commits（`feat:` / `fix:` / `refactor:` / `docs:` / `chore:`）。`build/` 与临时日志不入库；真机部署与重启流程不在仓库脚本里自动化。
- README 是公开用户文档：不写设备专用 IP、token 或实测流水账。
