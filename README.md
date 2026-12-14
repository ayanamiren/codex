# Codex for Win8.1

OpenAI [Codex CLI](https://github.com/openai/codex) 的 **Windows 8.1 x64** 版。基于官方 [`rust-v0.177.4`](https://github.com/openai/codex/releases/tag/rust-v0.177.4)，由 GitHub Actions 从本仓库源码编译，在 [Releases](https://github.com/ayanamiren/codex/releases) 下载。

- 分支 `win81`：官方 `rust-v0.177.4` + Win8.1 改动（兼容层源码在 [`codex-rs/win81/`](codex-rs/win81)）
- 版本号：`rust-v<官方版本>-win81.<N>`，`N` 是同一官方版本上的第几次发布
- 发布：推送 tag 后 [`rust-release`](.github/workflows/rust-release.yml) 自动编译、核对导入表（不允许有 Win10 才有的系统函数）并创建 Release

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

---

以下为官方 README 原文。

<p align="center"><strong>Codex CLI</strong> is a coding agent from OpenAI that runs locally on your computer.
<p align="center">
  <img src="https://github.com/openai/codex/blob/main/.github/codex-cli-splash.png" alt="Codex CLI splash" width="80%" />
</p>
</br>
If you want Codex in your code editor (VS Code, Cursor, Windsurf), <a href="https://developers.openai.com/codex/ide">install in your IDE.</a>
</br>If you want the desktop app experience, run <code>codex app</code> or visit <a href="https://chatgpt.com/codex?app-landing-page=true">the Codex App page</a>.
</br>If you are looking for the <em>cloud-based agent</em> from OpenAI, <strong>Codex Web</strong>, go to <a href="https://chatgpt.com/codex">chatgpt.com/codex</a>.</p>

---

## Quickstart

### Installing and running Codex CLI

Run the following on Mac or Linux to install Codex CLI:

```shell
curl -fsSL https://chatgpt.com/codex/install.sh | sh
```

Run the following on Windows to install Codex CLI:

```shell
powershell -ExecutionPolicy ByPass -c "irm https://chatgpt.com/codex/install.ps1 | iex"
```

The standalone installers download from `https://releases.openai.com/codex` by default and fall back to GitHub Releases if a metadata or asset download is unavailable. To force GitHub Releases, set `CODEX_INSTALLER_USE_RELEASES_OPENAI_COM` to `false` (`0` and `no` are also accepted):

```shell
curl -fsSL https://chatgpt.com/codex/install.sh | CODEX_INSTALLER_USE_RELEASES_OPENAI_COM=false sh
```

```powershell
$env:CODEX_INSTALLER_USE_RELEASES_OPENAI_COM='false'; irm https://chatgpt.com/codex/install.ps1 | iex
```

Codex CLI can also be installed via the following package managers:

```shell
# Install using npm
npm install -g @openai/codex
```

```shell
# Install using Homebrew
brew install --cask codex
```

Then simply run `codex` to get started.

<details>
<summary>You can also go to the <a href="https://github.com/openai/codex/releases/latest">latest GitHub Release</a> and download the appropriate binary for your platform.</summary>

Each GitHub Release contains many executables, but in practice, you likely want one of these:

- macOS
  - Apple Silicon/arm64: `codex-aarch64-apple-darwin.tar.gz`
  - x86_64 (older Mac hardware): `codex-x86_64-apple-darwin.tar.gz`
- Linux
  - x86_64: `codex-x86_64-unknown-linux-musl.tar.gz`
  - arm64: `codex-aarch64-unknown-linux-musl.tar.gz`

Each archive contains a single entry with the platform baked into the name (e.g., `codex-x86_64-unknown-linux-musl`), so you likely want to rename it to `codex` after extracting it.

</details>

### Using Codex with your ChatGPT plan

Run `codex` and select **Sign in with ChatGPT**. We recommend signing into your ChatGPT account to use Codex as part of your Plus, Pro, Business, Edu, or Enterprise plan. [Learn more about what's included in your ChatGPT plan](https://help.openai.com/en/articles/11369540-codex-in-chatgpt).

You can also use Codex with an API key, but this requires [additional setup](https://developers.openai.com/codex/auth#sign-in-with-an-api-key).

## Docs

- [**Codex Documentation**](https://developers.openai.com/codex)
- [**Contributing**](./docs/contributing.md)
- [**Installing & building**](./docs/install.md)
- [**Open source fund**](./docs/open-source-fund.md)

This repository is licensed under the [Apache-2.0 License](LICENSE).
