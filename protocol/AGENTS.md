# protocol 包

纯 Blood 协议库：无 FFI、无能力声明，被 sender 与 agent 共同依赖。所有帧小端序，帧头 8 字节、事件 8 字节、Point 4 字节。

- 常量 `PROTOCOL_VERSION`、帧 kind、事件 kind、Focus/Leave flags、发现报文长度都在 `wire.blood`。
- 公开 API 是两端的唯一线协议来源；`key_event` 等仅内部/测试使用的辅助函数保持 `priv`，避免扩大公开接口。
- 修改任何编码、长度、校验或版本逻辑，必须同步更新 `wire_tests.blood`（正常往返、截断、坏 kind、坏长度、发现 HMAC/nonce、Focus/Leave）以及 `README.md` 的协议章节。
- `peek_frame` 只判断完整帧；`consume_frame` 负责从接收缓冲头部丢弃一帧。当前容忍 `eager_front_compact` 提示（见根 `blood-lint.json`），若改为偏移游标需删除豁免并补部分帧测试。
- 验证：在仓库根目录运行 `pwsh -NoProfile -File scripts/build.ps1 -Task test -TestFilter protocol`，或跑完整 `scripts/build.ps1`。
