# AGENTS.md

本仓库协作要点，来自 2026-12-14 两个 session（SSH 工单接入、摇杆中键息屏）和 2026-12-15 的 DSH 气泡状态延迟。只记命令和坑。

## 构建

### 固件（pico v3）

```powershell
cd firmware
$env:PATH = "$HOME\.cargo\bin;$env:PATH"                  # 缺 cargo 会构建失败
$env:PLATFORMIO_SETTING_ENABLE_TELEMETRY = 'No'
$env:UV_INDEX_URL = 'https://pypi.tuna.tsinghua.edu.cn/simple'
$env:PIP_INDEX_URL = 'https://pypi.tuna.tsinghua.edu.cn/simple'
$env:WAMR_ROOT = 'C:/Users/zhang/HachimoDock/firmware/.pio/wamr-cache/wasm-micro-runtime-<hash>'
..\.build-venv\Scripts\python.exe -m platformio run -e esp32_p4_pico_v3
```

- PlatformIO 必须是 **6.1.19**（6.1.18 不支持 v3），装在仓库根目录 `.build-venv`。
- `WAMR_ROOT` 必须**正斜杠**绝对路径，反斜杠会失败。
- 首次构建卡在 `idf_tools.py` 下载时：预装 esptool、补齐 `tool-cmake`/`tool-ninja`、给 IDF 的 Python 装 pyyaml；或 patch `~/.platformio/platforms/espressif32/platform.py` 复用已有工具（补丁在仓库外，重装会丢）。
- `firmware/tools/p4.ps1` 只支持 v1（写死 `esp32_p4_evboard`），pico v3 用上面的命令。

### 客户端

```powershell
cd pc
npm run build:win          # MSVC，约 10 分钟，出 NSIS/MSI
# NSIS 从 GitHub 下载超时（failed to bundle project timeout: global）时：
$env:PATH = "$HOME\.cargo\bin;$env:PATH"
.\node_modules\.bin\tauri.cmd build --no-bundle
```

- **不要用 `cargo build --release` 的 exe**：没有 `custom-protocol`，界面会加载 `localhost:4173` 报"无法访问此页面"。发布必须走 `tauri build`。
- 无安装包时直接替换 `%LOCALAPPDATA%\Programs\Hachimodock\Hachimodock.exe`：先备份、停进程、再覆盖。
- `--no-bundle` 的产物是 `pc/src-tauri/target/release/pet-manager-tauri.exe`（约 86 MB），覆盖时要改名 `Hachimodock.exe`。
- 构建进度以日志 `Finished release profile` + exe 时间戳为准；用 `... | Tee-Object | Select-Object -Last N` 包着跑时**退出码不可信**（这次构建成功但作业 exit 1）。同一条命令本机一次 5m21s，一次长时间无进展，别只盯 rustc 进程。
- 替换前用 `Get-CimInstance Win32_Process | ? { $_.ExecutablePath -like '*Hachimodock*' }` 找进程（`Get-Process Hachimodock` 这次没列出来），停主进程并等 bridge 的 `node.exe` 子进程退出。否则 `Copy-Item` 报"正由另一进程使用"；覆盖失败后再 `Start-Process` 起第二个实例，日志是 `[desktop-launch] USB safety storage unavailable` + Chromium `Failed to unregister class`，容易误判成新包坏了。
- 验证改动进了包：在 `pc/dist/assets/App-*.js` 里搜压缩后的常量（这次是 `const vd=750,rb=5e3,ib=1e3`）。
- 客户端窗口**最小化**时 WebView2 会节流定时器，设备卡片/气泡刷新变慢（原有行为，排查时别最小化）。

## 烧录

```powershell
# 先关客户端释放 COM4
Get-Process Hachimodock -ErrorAction SilentlyContinue | Stop-Process -Force

& "$HOME\.platformio\penv\Scripts\esptool.exe" --chip esp32p4 --port COM4 --baud 115200 `
  --connect-attempts 10 --before default-reset --after hard-reset --no-stub `
  write-flash -z --flash-mode dio --flash-freq 80m --flash-size 32MB `
  0x2000  bootloader.bin `
  0x8000  partitions.bin `
  0x10000 firmware.bin `
  0x610000 ota_data_initial.bin
```

- 偏移以 `firmware/partitions.csv` 为准（`otadata=0x610000`）；`p4.ps1` 里的 `0x510000` 已过期，别照抄。
- 只更新应用分区写 `0x10000 firmware.bin`，保留 NVS/组件。
- 921600+stub 本机不稳，用 115200+`--no-stub`；不要 `--force` 绕芯片检查。
- 烧完把 `firmware.bin` 拷到 `pc/src-tauri/firmware/esp32-p4/firmware-pico-v3.bin`（和已安装目录同名文件），供客户端 USB/OTA 升级。

## 测试

```powershell
node --test pc/src/dashboard/screen-toggle-default.test.js   # 需 pc/node_modules
node --test pc/src/dashboard/useAgentSessionFeed.test.js pc/src/lib/p4-session-service.test.js pc/src/lib/session-display.test.js pc/src/DeviceDashboard.test.js
cd pc/src-tauri; cargo check --release --lib
python -c "import sys; sys.path.insert(0, r'firmware/tests'); import protocol_contract_test as t; t.test_p4_hardware_inputs_are_debounced_persistent_and_configurable(); t.test_p4_runtime_initializes_waveshare_lcd_bsp()"
```

本机 `cargo test` 会报 `STATUS_ENTRYPOINT_NOT_FOUND`（DLL 入口点，非代码问题）。
固件 host 测试（`firmware/tests` 里 `compile_run` 那批）需要 `cc`；本机没有，改 `pet_p4_protocol.c` 之类逻辑只能刷机实测。

## 按键动作跨端改动（`screen_toggle` 模板）

漏一层就"按了没反应 / 下拉里没有 / 设备不认"：

1. **固件** `pet_p4_input.c`：动作白名单 + `add_default_binding` + 升 `PET_P4_INPUT_CONFIG_VERSION` 并加迁移（只改出厂默认，用户自定义保留）+ 派发处本地消费（`handledLocally`）。
2. **客户端**：`DeviceDashboard.jsx` 选项/默认值、`button-config.js` 版本迁移、`lib.rs` 的 `is_allowed_button_config_action` 白名单。
3. **文档/测试**：`protocol.md` + 两份 README 按键表；`protocol_contract_test.py`、`screen-toggle-default.test.js`。
4. **顺序**：先刷固件再换客户端；旧客户端期间别点"同步按钮配置"（会把映射写回旧默认）。

## 息屏实现

- 摇杆中键长按（约 700 ms）切换，亮度沿用设置，不切页面、不停止组件。
- **ST7701S 背光固定，只关背光无效**：必须先 `esp_lcd_panel_disp_on_off(panel, !off)` 关面板，再尝试关背光；任一成功即视为息屏。NV3049F 用亮度接口恢复。
- 状态用 `atomic_bool g_screen_off`；息屏时改亮度只写 NVS，不点亮。
- 验证：串口 `input/config-query` 看绑定，`input/event` 看 `action=screen_toggle`、`handledLocally=true`，`diagnostics/query` 看 `lcdPanel`。

## 会话显示链路（设备气泡 / 卡片状态）

- 竖屏主页面 = 宠物气泡 + 会话卡片；**气泡优先用选中卡片的状态**（`pet_p4_state_effective_lifecycle` ← `selected_session_lifecycle`），卡片不刷新，气泡就一直显示旧状态（如「已完成」+ 对勾）。
- 卡片状态来自 PC `session/current`，源头是 `useAgentSessionFeed` → `/agent/sessions` 快照。DSH 在 bus 上**没有事件流**（`sessionStatusProvider`、`sessionEventProvider` 对 `deepseek-harness` 都为空），原来 5s 轮询；2026-12-15 起 DSH 改 1s（`P4_DSH_SESSION_SNAPSHOT_POLL_MS`），其它 Agent 保持 5s。
- 终端态保留 60s（`DEVICE_SESSION_TERMINAL_HOLD_MS` / `PET_P4_DONE_HOLD_MS`）：上一轮结束的 ✓ 是正常的，**新一轮开头**卡片没刷新才是 bug。
- 固件还有一条旧逻辑：`state/*` 话题 → `mark_current_session_terminal()` 把终态写进**当前选中**卡片且不推进 revision，之后队列同 revision 的 working 会被忽略（`revision_is_same && !active(previous)`）。多会话/快速续轮时可能让 ✓ 滞留；未真机验证、未修。
- 气泡/卡片都靠轮询，下限≈轮询间隔；要更快得把 DSH 插件 `/events` 接进 bus（需要 relay token，bus token 访问 `/events` 是 403）。

## 只读排查（不占 COM4）

- `~/.claw-pet/bridge-runtime/client.json`：`busPort`(8181) + `tokens.read`；`GET /agent/sessions?agentId=deepseek-harness` 看 PC 侧状态，`/agent/session-events` 对 DSH 为空。
- `~/.claw-pet/dsh-bridge/capability.json`：`baseUrl` + `tokens.bus`；`GET /sessions` 看插件侧 `state/status/active/transitionRevision/sourceSeq`。
- `%TEMP%\pet-manager-bridge-state\deepseek-harness*.json` 是 DSH monitor（1.5s）写给设备的状态；设备实际收 `state/deepseek-harness`。
- 客户端 stderr 可用 `Start-Process -RedirectStandardError` 抓：`[usb-auto] connected …`、`[usb-forwarder] sent state/...`。

## SSH 工单数据源

- `pc/src-tauri/src/superagent_data.rs`：每 20 秒 `ssh <host> <command>`，TTL 45s，超时 12s；配置在 `%LOCALAPPDATA%\HachimoDockSuperagent\provider.json`。
- 接入点：`local_telemetry.rs`、`pc/skills/petui/scripts/local_telemetry_sources.json`、`component_app.rs` 的 `refresh_source` 白名单；组件 `application.json` 用 `local-telemetry`，不再有 `pc/plugin.py`。
- 限制：组件最多 8 个 host 变量（当前用 7 个）、字符串 63 字节；data 列表 20 行、标题约 36 字节。
- 远端脚本 `~/bin/dsh-tickets.py` 不在版本库，且必须只读（`x-orchestrator-request: 1` 调 loopback API）。

### 主屏跟随目标 `superagent`（2026-12-16）

- 客户端把「超级工单」加入跟随主体列表（`agent-appearance-config.js` 的 `builtin` 选项）；主屏按普通 `session/current` 对话卡片显示：汇总卡（待处理数、运行/排队、24h 接单/结束）在前，后面是待处理工单卡（最多 7 张）。
- 数据出口：`superagent_data.rs::follow_snapshot()` → Tauri 命令 `superagent_follow_snapshot`；前端在 `useAgentSessionFeed.js` 的 `superagent` 分支（2s 轮询）调用，`superagent-follow.js` 负责行映射。切换目标时的初始快照在 `DeviceContext.jsx` 取同一个命令。
- **新增 Tauri 命令必须加入 `pc/src-tauri/permissions/local-app-commands.json`**，否则 invoke 报 `not allowed by ACL`；本轮曾因此只显示“休息中”而没有卡片，且错误被 UI 静默吞掉。
- 远端脚本必须输出 `items[].id` 与 `updatedAt`，否则 `follow_snapshot` 因缺少工单 ID 跳过工单卡（2026-12-16 已把远端的 `~/bin/dsh-tickets.py` 更新为带 `id` 的版本）。
- 固件 `pet_p4_protocol.c` 的 `handle_session_current` 只对 `agent_id == "superagent"` 接受 `idle` 会话卡；`pet_p4_renderer.c` 的连接名称表加“超级工单”。其他 Agent 的 idle 仍不显示。
- 已验证：客户端选超级工单后，串口截图显示“USB 已连接 · 超级工单”、汇总卡与待审核工单卡；`superagent_follow_snapshot` 返回 summary + ticket 两行。

## 纪律

- 没跑过的写"没跑"；编译通过不等于功能通过，设备行为要真机确认。
- 构建产物（`.pio/`、`target/`、`*.bin`）不进版本库；升级客户端先备份 exe 并给出回退路径。
- 先确认「主页面 / 气泡 / 对勾 / 卡片」指哪个界面再下钻（这次按卡片查了 1 小时，实际是气泡）。
- 读 JSON 用 `[IO.File]::ReadAllText($p, [Text.Encoding]::UTF8)`；`Get-Content | ConvertFrom-Json` 在中文/编码下会失败，且失败时变量保留上一份值，别当"内容相同"。
- DSH 会话存档 `~/.dsh/sessions/--C-Users-zhang-<proj>--/session-*/session.v4.jsonl.zstd` 可复盘用户原话（Node 24 `zlib.zstdDecompressSync`）。
