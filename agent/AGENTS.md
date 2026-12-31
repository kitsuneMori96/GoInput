# agent 包

接收端：单线程单客户端，校验 hello token 后回 Welcome，按发送端绝对坐标批量注入键鼠；无常驻日志、无服务/自启/休眠保持。

- 入口 `agent.main`；`main.blood` 负责参数解析、监听、每连接握手与会话循环、看门狗（`SO_RCVTIMEO=2.5s`）。`win/inject_win.c` 是 `SendInput` 绝对坐标注入、按键/按钮释放与 Focus/unfocus；`win/discover_win.c` 是 UDP 34567 发现应答线程（HMAC-SHA256 over nonce，token 不明文发送）。
- **只渲染，不推断离开**：Focus(enter) 把光标放到左边缘归一化 y；Input 批次直接按 `MouseAbs` 绝对坐标注入；是否离开 Go 由发送端 `Focus(cancel)` 决定。不要再根据 `GetCursorPos` 碰左边缘发 Leave，不要修改接收端指针速度/加速。
- **清理保证**：Focus(cancel)、EOF、协议错误、看门狗、Bye、退出都必须释放所有已按下键/按钮并把光标停到屏幕右下角；`serve_client` 的 `defer` 是最后防线。
- **低占用/隐私**：默认无日志（`--log` 才打印低频 hello/focus/断开统计）；单客户端；发现应答无状态且不影响 TCP 会话。
- 参数解析保持纯函数 `parse_options(args, env_token)`，由 `parse_args()` 只负责读环境；新增参数时在 `tests.blood` 补默认值、覆盖、非法值/缺值用例。`decode_input`/`decode_point` 同样在 `tests.blood` 覆盖。
- 新增 FFI 符号需同步 `package.blood` 的 `symbols`/`c_sources`/`libs` 与 C 端 `gi_agent_*` 导出。
- 验证：`pwsh -NoProfile -File scripts/build.ps1 -Task test -TestFilter agent` 或完整 `scripts/build.ps1`；`scripts/smoke.ps1` 会以 `--once` 起真实 agent 做本机回环冒烟。
