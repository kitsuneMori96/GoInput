# GoInput

用 Blood 语言写的 MSI → Surface Go 键鼠转发：MSI 采集键鼠并经长连接发送，Surface Go 负责把事件注入本机（UI 测试机放在旁边使用）。MSI 承担采集、批处理、重连、心跳与统计；Go 侧只做监听、校验、注入，保持单线程阻塞与极低占用。

## 结构

- `protocol/`：纯 Blood 协议包（无 FFI、无能力）。8 字节帧头（len u16、kind u8、flags u8、seq u32）与 8 字节事件（kind u8、flags u8、a u16、b u16、r u16，小端）。
- `agent/`：Go 端入口 `agent.main`。监听 TCP、校验 Hello token、回 Welcome、P1 阶段把 Input 帧回显为同 seq 的 Pong。
- `sender/`：MSI 端入口 `sender.main`。P1 阶段发送合成 Input 帧测往返时延。
- `scripts/build.ps1`：check / test / lint / build。

## 构建

```powershell
pwsh -NoProfile -File scripts/build.ps1            # check + test + lint + build 到 build/
pwsh -NoProfile -File scripts/build.ps1 -Task test
```

脚本自动发现 Blood（`D:\soft\SDK\blood\bin\blood.exe`）与 Clang（`D:\soft\SDK\llvm_admin\LLVM\bin\clang.exe`），并默认设置 `BLOOD_CPU=generic`：Surface Go 的 4415Y 没有 AVX2，默认 x86-64-v3 产物会在 Go 上报 `0xC000001D` 非法指令退出。

## P1 联调

```powershell
# Go 端（监听 0.0.0.0:34567）
goagent.exe --bind 0.0.0.0 --port 34567 --token <token>
# MSI 端
gosender.exe --addr 192.168.144.137:34567 --token <token> --count 60 --interval-ms 8
```

第一轮实测（2026-12-28）：局域网直连往返均值约 6.6ms，tailnet 约 7.7ms；Go 端常驻 RSS 3.5MB、线程 3、空闲 CPU≈0。
