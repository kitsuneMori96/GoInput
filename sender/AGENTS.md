# sender 包

发送端：Win32 低级钩子 + Raw Input 采集，维持一条直连 TCP 会话，把键盘/鼠标事件转发给接收端。

- 入口 `sender.main`；`main.blood` 管连接（缓存地址 → 局域网/UDP 发现 → Tailscale 对端单播 → 固定候选）、握手、会话循环、8ms 批量 flush、控制台与重连。`win.blood` 是 `SenderWin` 绑定和纯函数（重连退避、地址候选、广播地址、ballistics、定点/归一化坐标）。`win/capture_win.c` 是钩子、隐藏窗口、事件环/命令环与鼠标配置读取；`win/peers_win.c` 枚举 Tailscale 对端。
- **光标唯一权威**：LOCAL 下本地处理并检测右边缘；进入 Go 后维护 `gx/gy` 定点坐标，每次 Raw Input 经 `ballistics_*` 得整数像素增量后积分，发送 `MouseAbs`；仅当 `gx < 0` 时发 `Focus(cancel)` 并 `enter_local(ny)`。不要退回“接收端碰边发 Leave”的旧模型。
- **ballistics 语义**：复现 Windows 默认 SmoothMouse 曲线（`m = max + min/2`、X/Y 分段曲线、跨段平均、按轴向零截断余量、EPP 开关、滑块系数、DPI 缩放）。`SPI_GETMOUSE` 全零时回退注册表 `MouseSpeed`。改这里必须同步 `win_tests.blood` 并做真机手感验证。
- **时序不改无据**：`FLUSH_MS = 8`、按键/按钮/滚轮立即 flush、每帧最多 256 事件、空闲 500ms Ping、2.5s 失联、1/2/5/10/30s 退避。历史性能改动（调合包/唤醒/Pong）引入过误 Leave 与低帧率回归，没有实测不要动。
- **暂停/离开**：暂停时忽略右边缘进入；若已在 Go 立即 `Focus(cancel)`、清空待发批次并切回 LOCAL；`Ctrl+Alt+F9` 强制回本机；退出/`--seconds` 到时有序取消 Focus 并放回光标。
- 新增 FFI 符号需同时改 `package.blood` 的 `symbols`/`c_sources`/`libs` 与 C 端 `gi_sender_*` 导出；Win32 库目前含 `user32,kernel32,winmm,iphlpapi,advapi32`。
- 纯函数测试在 `win_tests.blood`；验证用 `pwsh -NoProfile -File scripts/build.ps1 -Task test -TestFilter sender` 或完整 `scripts/build.ps1`。部署到 MSI 前先停正在运行的 `gosender.exe`（或构建到 `-OutDir` 临时目录再替换）。
