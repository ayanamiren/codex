### 与官方 Codex 的区别

- 能在 **Windows 8.1 x64** 上运行：编译目标是 Rust 的 `x86_64-win7-windows-gnu`（MinGW-w64 交叉编译），官方 Windows 版要求 Windows 10 以上。
- 8.1 控制台兼容：自动判断终端能否处理 ANSI 控制码，不能时（8.1 自带黑框、Winc 内置终端等）改用 8.1 控制台 API 画界面；ConEmu 下直接交给 ConEmu 显示。中文宽度启动时实测。
- 7 个 Windows 10 才有的系统函数换成运行时查找，8.1 上用老 API 实现；没有 ConPTY 时用普通管道运行命令。
- 默认不自动启动后台服务（`daemon_auto_start`），单个 exe 不需要 `--no-daemon`。
- 没有编进 V8（实验性“代码模式”），其他功能不变。
- 程序出错时把详细日志写到 `%TEMP%\codex-win81-debug.log`。
- 更新：只检查本仓库的 Release（不再查官方）。有新版时启动会弹窗询问“立即更新 / 跳过 / 跳过此版本”，选立即更新（或运行 `codex update`）会从本仓库下载 zip，用 Release 里的 `.sha256` 文件校验 SHA256，通过后把正在运行的 `codex.exe` 改名为 `codex.exe.old` 并换上新版，重启 Codex 生效（下次启动自动删除 `.old`）。校验文件缺失或不匹配就放弃更新、保留原版本。绝不会运行官方安装脚本、npm 或 brew。exe 所在文件夹不可写时请以管理员身份运行 `codex update`，或手动下载替换。不想检查可在 `config.toml` 里设 `check_for_update_on_startup = false`。

### 下载与使用

1. 下载 `codex-x86_64-win7-windows-gnu.exe.zip`，解压得到 `codex.exe`。
2. 放到任意文件夹（建议加入 PATH），在项目文件夹里运行 `codex`。
3. 这个版本只支持 Responses 接口（`/v1/responses`），使用 OpenAI 兼容的 API 时服务商必须支持它。

### 已知限制

- 只有 64 位。
- Windows 沙箱按 Win10/11 设计，8.1 上可能用不了，需要时在 `config.toml` 里设 `sandbox_mode = "danger-full-access"`（只在信任的文件夹里用）。
- 8.1 自带控制台只有 16 色。
- 根证书太旧时 HTTPS 可能报错，请先把 Windows 更新装全。
