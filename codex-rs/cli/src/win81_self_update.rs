//! Codex for Win8.1: self-update from the ayanamiren/codex GitHub releases.
//!
//! The upstream updaters (npm, Homebrew, the standalone `install.ps1`) would
//! replace this build with one that needs Windows 10, so they are never run.
//! Instead this module:
//!
//! 1. reads the latest release tag of ayanamiren/codex,
//! 2. downloads `<asset>.sha256` and the release zip next to `codex.exe`,
//! 3. verifies the zip (and the extracted `codex.exe`, when listed) by SHA256;
//!    a missing or mismatching checksum aborts the update,
//! 4. renames the running `codex.exe` to `codex.exe.old` (Windows allows
//!    renaming a running image) and moves the new file into place, rolling
//!    back on failure. The next start removes `codex.exe.old`.

use std::io::Read;
use std::io::Seek;
use std::io::SeekFrom;
use std::io::Write;
use std::path::Path;
use std::path::PathBuf;
use std::time::Duration;

use anyhow::Context;
use codex_http_client::ClientRouteClass;
use codex_http_client::HttpClientFactory;
use codex_http_client::OutboundProxyPolicy;
use codex_http_client::RouteAwareClientPool;
use codex_login::default_client::default_headers;
use serde::Deserialize;
use sha2::Digest;
use sha2::Sha256;

/// Win8.1 build number of this binary. Must match `WIN81_BUILD` in
/// codex-rs/tui/src/update_versions.rs and codex-rs/cli/src/doctor/updates.rs.
pub(crate) const WIN81_BUILD: u64 = 2;

pub(crate) const RELEASES_LATEST_URL: &str = "https://github.com/ayanamiren/codex/releases/latest";
const LATEST_RELEASE_API_URL: &str =
    "https://api.github.com/repos/ayanamiren/codex/releases/latest";
const DOWNLOAD_BASE_URL: &str = "https://github.com/ayanamiren/codex/releases/download";
const ASSET_NAME: &str = "codex-x86_64-win7-windows-gnu.exe.zip";
const EXE_IN_ZIP: &str = "codex.exe";

const MAX_ZIP_BYTES: u64 = 1024 * 1024 * 1024;
const MAX_EXE_BYTES: u64 = 2 * 1024 * 1024 * 1024;
const MAX_CHECKSUM_BYTES: usize = 64 * 1024;
const CHUNK_TIMEOUT: Duration = Duration::from_secs(120);
const SMALL_REQUEST_TIMEOUT: Duration = Duration::from_secs(60);

/// Version of this binary in release-tag form, e.g. "0.177.4-win81.2".
pub(crate) fn current_version() -> String {
    format!("{}-win81.{WIN81_BUILD}", env!("CARGO_PKG_VERSION"))
}

/// Runs the self-update to completion. Called after the TUI has restored the
/// terminal (update prompt) or from `codex update`.
///
/// The work runs on its own thread with a private runtime so this can be called
/// from synchronous code that itself runs inside the main Tokio runtime.
pub(crate) fn run() -> anyhow::Result<()> {
    let result = std::thread::Builder::new()
        .name("codex-win81-self-update".to_string())
        .spawn(|| -> anyhow::Result<()> {
            let runtime = tokio::runtime::Builder::new_current_thread()
                .enable_all()
                .build()?;
            runtime.block_on(run_async())
        })?
        .join()
        .map_err(|_| anyhow::anyhow!("the update thread panicked"))?;
    if let Err(err) = &result {
        eprintln!();
        eprintln!("更新未完成，当前版本保持不变：{err:#}");
        eprintln!("可以手动下载最新版本：{RELEASES_LATEST_URL}");
    }
    result
}

/// Removes `codex.exe.old` left behind by a previous update. Errors are
/// ignored: another Codex process may still be running the old image.
#[cfg_attr(not(windows), allow(dead_code))]
pub(crate) fn cleanup_previous_update() {
    let Ok(exe) = std::env::current_exe() else {
        return;
    };
    for candidate in old_exe_candidates(&exe) {
        if candidate.exists() {
            let _ = std::fs::remove_file(&candidate);
        }
    }
}

async fn run_async() -> anyhow::Result<()> {
    let exe = std::env::current_exe().context("cannot locate the running codex.exe")?;
    let dir = exe
        .parent()
        .map(Path::to_path_buf)
        .ok_or_else(|| anyhow::anyhow!("cannot determine the folder of {}", exe.display()))?;
    let current = current_version();

    println!();
    println!("正在检查更新（{RELEASES_LATEST_URL}）…");
    let pool = RouteAwareClientPool::new(
        HttpClientFactory::new(OutboundProxyPolicy::RespectSystemProxy)
            .with_system_proxy_fallback(),
        ClientRouteClass::Other,
    )
    .with_legacy_custom_ca_fallback();

    let tag = latest_tag(&pool).await?;
    let latest = version_from_tag(&tag)
        .ok_or_else(|| anyhow::anyhow!("unexpected release tag `{tag}`"))?;
    if is_newer(&latest, &current) != Some(true) {
        println!("已经是最新版本：{current}（最新发布：{latest}）");
        return Ok(());
    }
    println!("发现新版本：{current} -> {latest}");

    // Fail early, before downloading ~200 MB, when the folder is read-only.
    let mut zip_file = tempfile::Builder::new()
        .prefix(".codex-update-")
        .suffix(".zip")
        .tempfile_in(&dir)
        .map_err(|err| not_writable_error(&dir, err))?;

    let checksum_url = format!("{DOWNLOAD_BASE_URL}/{tag}/{ASSET_NAME}.sha256");
    let checksums = fetch_small_text(&pool, &checksum_url)
        .await
        .with_context(|| format!("无法获取校验文件 {checksum_url}，已取消自动更新"))?;
    let expected_zip = parse_sha256_sums(&checksums, ASSET_NAME)
        .ok_or_else(|| anyhow::anyhow!("校验文件里没有 {ASSET_NAME} 的 SHA256，已取消自动更新"))?;
    let expected_exe = parse_sha256_sums(&checksums, EXE_IN_ZIP);

    let zip_url = format!("{DOWNLOAD_BASE_URL}/{tag}/{ASSET_NAME}");
    let actual_zip = download_to(&pool, &zip_url, zip_file.as_file_mut()).await?;
    if !actual_zip.eq_ignore_ascii_case(&expected_zip) {
        anyhow::bail!(
            "下载的文件校验失败（SHA256 不匹配：期望 {expected_zip}，实际 {actual_zip}），已放弃更新"
        );
    }
    println!("SHA256 校验通过。");

    println!("正在解压 {EXE_IN_ZIP}…");
    let mut new_exe = tempfile::Builder::new()
        .prefix(".codex-update-")
        .suffix(".exe")
        .tempfile_in(&dir)
        .map_err(|err| not_writable_error(&dir, err))?;
    let actual_exe = extract_exe(zip_file.as_file_mut(), new_exe.as_file_mut())?;
    if let Some(expected_exe) = expected_exe
        && !actual_exe.eq_ignore_ascii_case(&expected_exe)
    {
        anyhow::bail!("解压出的 {EXE_IN_ZIP} 校验失败（SHA256 不匹配），已放弃更新");
    }
    drop(zip_file);
    new_exe.as_file().sync_all().ok();

    replace_exe(&exe, new_exe.into_temp_path())?;
    println!();
    println!("更新完成：{current} -> {latest}。重启 Codex 生效。");
    Ok(())
}

fn not_writable_error(dir: &Path, err: std::io::Error) -> anyhow::Error {
    if err.kind() == std::io::ErrorKind::PermissionDenied {
        anyhow::anyhow!(
            "没有权限写入 {}。请以管理员身份运行 `codex update`，或手动下载替换",
            dir.display()
        )
    } else {
        anyhow::anyhow!("无法在 {} 创建临时文件：{err}", dir.display())
    }
}

#[derive(Deserialize)]
struct ReleaseInfo {
    tag_name: String,
}

async fn latest_tag(pool: &RouteAwareClientPool) -> anyhow::Result<String> {
    match tokio::time::timeout(SMALL_REQUEST_TIMEOUT, latest_tag_from_redirect(pool)).await {
        Ok(Ok(tag)) => return Ok(tag),
        Ok(Err(err)) => tracing::debug!("releases page redirect lookup failed: {err}"),
        Err(_) => tracing::debug!("releases page redirect lookup timed out"),
    }
    let request = async {
        let info = pool
            .get(LATEST_RELEASE_API_URL)
            .headers(default_headers())
            .send()
            .await?
            .error_for_status()?
            .json::<ReleaseInfo>()
            .await?;
        anyhow::Ok(info.tag_name)
    };
    tokio::time::timeout(SMALL_REQUEST_TIMEOUT, request)
        .await
        .map_err(|_| anyhow::anyhow!("timed out while checking the latest release"))?
        .context("cannot read the latest release of ayanamiren/codex")
}

async fn latest_tag_from_redirect(pool: &RouteAwareClientPool) -> anyhow::Result<String> {
    let response = pool
        .get(RELEASES_LATEST_URL)
        .headers(default_headers())
        .send()
        .await?;
    let mut candidates = vec![response.url().to_string()];
    if let Some(location) = response.headers().get(http::header::LOCATION)
        && let Ok(location) = location.to_str()
    {
        candidates.push(location.to_string());
    }
    candidates
        .iter()
        .find_map(|url| tag_from_release_url(url))
        .ok_or_else(|| anyhow::anyhow!("no release tag in redirect from {RELEASES_LATEST_URL}"))
}

async fn fetch_small_text(pool: &RouteAwareClientPool, url: &str) -> anyhow::Result<String> {
    let request = async {
        let mut response = pool
            .get(url)
            .headers(default_headers())
            .send()
            .await?
            .error_for_status()?;
        let mut body = Vec::new();
        while let Some(chunk) = response.chunk().await? {
            body.extend_from_slice(&chunk);
            anyhow::ensure!(body.len() <= MAX_CHECKSUM_BYTES, "checksum file is too large");
        }
        anyhow::Ok(String::from_utf8_lossy(&body).into_owned())
    };
    tokio::time::timeout(SMALL_REQUEST_TIMEOUT, request)
        .await
        .map_err(|_| anyhow::anyhow!("request timed out"))?
}

/// Streams `url` into `file`, printing progress, and returns the SHA256 (hex).
async fn download_to(
    pool: &RouteAwareClientPool,
    url: &str,
    file: &mut std::fs::File,
) -> anyhow::Result<String> {
    println!("正在下载 {url}");
    let mut response = tokio::time::timeout(
        SMALL_REQUEST_TIMEOUT,
        pool.get(url).headers(default_headers()).send(),
    )
    .await
    .map_err(|_| anyhow::anyhow!("download did not start in time"))??
    .error_for_status()?;
    let total = response.content_length();
    if let Some(total) = total {
        anyhow::ensure!(total <= MAX_ZIP_BYTES, "release asset is unexpectedly large");
    }

    let mut hasher = Sha256::new();
    let mut received: u64 = 0;
    let mut last_report: u64 = 0;
    loop {
        let chunk = tokio::time::timeout(CHUNK_TIMEOUT, response.chunk())
            .await
            .map_err(|_| anyhow::anyhow!("download stalled for {}s", CHUNK_TIMEOUT.as_secs()))??;
        let Some(chunk) = chunk else {
            break;
        };
        received += chunk.len() as u64;
        anyhow::ensure!(received <= MAX_ZIP_BYTES, "release asset is unexpectedly large");
        hasher.update(&chunk);
        file.write_all(&chunk).context("cannot write the downloaded file")?;
        if received - last_report >= 2 * 1024 * 1024 {
            last_report = received;
            print_progress(received, total);
        }
    }
    print_progress(received, total);
    println!();
    if let Some(total) = total {
        anyhow::ensure!(
            received == total,
            "download ended early ({received} of {total} bytes)"
        );
    }
    file.flush()?;
    Ok(hex_lower(&hasher.finalize()))
}

fn print_progress(received: u64, total: Option<u64>) {
    let mb = |bytes: u64| bytes as f64 / (1024.0 * 1024.0);
    let line = match total {
        Some(total) if total > 0 => format!(
            "\r  已下载 {:.1} / {:.1} MB（{}%）",
            mb(received),
            mb(total),
            received * 100 / total
        ),
        _ => format!("\r  已下载 {:.1} MB", mb(received)),
    };
    let mut stdout = std::io::stdout();
    let _ = stdout.write_all(line.as_bytes());
    let _ = stdout.flush();
}

/// Extracts `codex.exe` from the zip in `zip_file` into `out` and returns its
/// SHA256 (hex).
fn extract_exe(zip_file: &mut std::fs::File, out: &mut std::fs::File) -> anyhow::Result<String> {
    zip_file.seek(SeekFrom::Start(0))?;
    let mut archive = zip::ZipArchive::new(&mut *zip_file).context("the download is not a valid zip")?;
    let mut entry = archive
        .by_name(EXE_IN_ZIP)
        .with_context(|| format!("{EXE_IN_ZIP} is missing from the release zip"))?;
    anyhow::ensure!(entry.size() <= MAX_EXE_BYTES, "{EXE_IN_ZIP} is unexpectedly large");
    let mut hasher = Sha256::new();
    let mut buf = vec![0u8; 1024 * 1024];
    let mut written: u64 = 0;
    loop {
        let n = entry.read(&mut buf).context("cannot unpack the release zip")?;
        if n == 0 {
            break;
        }
        written += n as u64;
        anyhow::ensure!(written <= MAX_EXE_BYTES, "{EXE_IN_ZIP} is unexpectedly large");
        hasher.update(&buf[..n]);
        out.write_all(&buf[..n]).context("cannot write the new codex.exe")?;
    }
    anyhow::ensure!(written > 0, "{EXE_IN_ZIP} in the release zip is empty");
    out.flush()?;
    Ok(hex_lower(&hasher.finalize()))
}

/// Swaps `new_exe` into `exe`: the running file becomes `codex.exe.old`.
fn replace_exe(exe: &Path, new_exe: tempfile::TempPath) -> anyhow::Result<()> {
    let old = pick_old_path(exe)?;
    std::fs::rename(exe, &old).map_err(|err| {
        if err.kind() == std::io::ErrorKind::PermissionDenied {
            anyhow::anyhow!(
                "没有权限替换 {}。请以管理员身份运行 `codex update`，或手动下载替换",
                exe.display()
            )
        } else {
            anyhow::anyhow!("无法重命名 {}：{err}", exe.display())
        }
    })?;
    if let Err(err) = new_exe.persist(exe) {
        // Roll back so the user keeps a working codex.exe.
        let rollback = std::fs::rename(&old, exe);
        return match rollback {
            Ok(()) => Err(anyhow::anyhow!(
                "无法放入新的 {}：{}（已恢复原文件）",
                exe.display(),
                err.error
            )),
            Err(rollback_err) => Err(anyhow::anyhow!(
                "无法放入新的 {}：{}；恢复原文件也失败了：{rollback_err}。请把 {} 改名回 {}",
                exe.display(),
                err.error,
                old.display(),
                exe.display()
            )),
        };
    }
    Ok(())
}

/// Chooses a free `codex.exe.old` name, removing a stale one when possible.
fn pick_old_path(exe: &Path) -> anyhow::Result<PathBuf> {
    for candidate in old_exe_candidates(exe) {
        if !candidate.exists() || std::fs::remove_file(&candidate).is_ok() {
            return Ok(candidate);
        }
    }
    anyhow::bail!(
        "旧版本文件仍被占用（{}.old）。请关闭所有 Codex 窗口后重试",
        exe.display()
    )
}

fn old_exe_candidates(exe: &Path) -> Vec<PathBuf> {
    let Some(name) = exe.file_name().and_then(|name| name.to_str()) else {
        return Vec::new();
    };
    let mut candidates = vec![exe.with_file_name(format!("{name}.old"))];
    candidates.extend((1..=5).map(|n| exe.with_file_name(format!("{name}.old.{n}"))));
    candidates
}

fn hex_lower(bytes: &[u8]) -> String {
    use std::fmt::Write as _;
    let mut out = String::with_capacity(bytes.len() * 2);
    for byte in bytes {
        let _ = write!(out, "{byte:02x}");
    }
    out
}

/// Finds the SHA256 for `file_name` in `sha256sum`-style text
/// (`<hex>  <name>` or `<hex> *<name>`).
fn parse_sha256_sums(text: &str, file_name: &str) -> Option<String> {
    text.lines().find_map(|line| {
        let line = line.trim();
        let (hash, name) = line.split_once(char::is_whitespace)?;
        let name = name.trim_start().trim_start_matches('*');
        let name = name.rsplit(['/', '\\']).next().unwrap_or(name);
        (name == file_name && is_sha256_hex(hash)).then(|| hash.to_ascii_lowercase())
    })
}

fn is_sha256_hex(value: &str) -> bool {
    value.len() == 64 && value.bytes().all(|byte| byte.is_ascii_hexdigit())
}

fn tag_from_release_url(url: &str) -> Option<String> {
    let (_, tag) = url.split_once("/releases/tag/")?;
    let tag = tag.split(['?', '#', '/']).next()?.trim();
    (!tag.is_empty()).then(|| tag.to_string())
}

fn version_from_tag(tag: &str) -> Option<String> {
    let version = tag.trim().strip_prefix("rust-v")?;
    parse_version(version).map(|_| version.to_string())
}

pub(crate) fn is_newer(latest: &str, current: &str) -> Option<bool> {
    Some(parse_version(latest)? > parse_version(current)?)
}

/// Parses "x.y.z" or "x.y.z-win81.N" into (x, y, z, N).
fn parse_version(value: &str) -> Option<(u64, u64, u64, u64)> {
    let value = value.trim();
    let (release, build) = match value.split_once('-') {
        Some((release, suffix)) => (release, suffix.strip_prefix("win81.")?.parse::<u64>().ok()?),
        None => (value, 0),
    };
    let mut parts = release.split('.');
    let major = parts.next()?.parse::<u64>().ok()?;
    let minor = parts.next()?.parse::<u64>().ok()?;
    let patch = parts.next()?.parse::<u64>().ok()?;
    if parts.next().is_some() {
        return None;
    }
    Some((major, minor, patch, build))
}

#[cfg(test)]
mod tests {
    use super::*;
    use pretty_assertions::assert_eq;

    const ZIP_HASH: &str = "d45cd40217ee757fd0f8f08e45e5e9067459714afa268e304ee2cff64c926b5b";
    const EXE_HASH: &str = "a5442891a67d056dd646492bf57f10051cc062d3c7b12a0f1e878a8a77a33b66";

    #[test]
    fn parses_sha256sum_output() {
        let text = format!("{ZIP_HASH}  codex-x86_64-win7-windows-gnu.exe.zip\n{EXE_HASH}  codex.exe\n");
        assert_eq!(parse_sha256_sums(&text, ASSET_NAME), Some(ZIP_HASH.to_string()));
        assert_eq!(parse_sha256_sums(&text, EXE_IN_ZIP), Some(EXE_HASH.to_string()));
        assert_eq!(parse_sha256_sums(&text, "other.zip"), None);
    }

    #[test]
    fn parses_binary_marker_paths_and_uppercase() {
        let upper = ZIP_HASH.to_ascii_uppercase();
        let text = format!("{upper} *dist/{ASSET_NAME}\r\n");
        assert_eq!(parse_sha256_sums(&text, ASSET_NAME), Some(ZIP_HASH.to_string()));
    }

    #[test]
    fn rejects_malformed_hashes() {
        assert_eq!(parse_sha256_sums(&format!("abc  {ASSET_NAME}"), ASSET_NAME), None);
        assert_eq!(parse_sha256_sums("", ASSET_NAME), None);
        let not_hex = "z".repeat(64);
        assert_eq!(parse_sha256_sums(&format!("{not_hex}  {ASSET_NAME}"), ASSET_NAME), None);
    }

    #[test]
    fn compares_win81_build_numbers() {
        assert_eq!(is_newer("0.177.4-win81.3", "0.177.4-win81.2"), Some(true));
        assert_eq!(is_newer("0.177.4-win81.2", "0.177.4-win81.2"), Some(false));
        assert_eq!(is_newer("0.178.0-win81.1", "0.177.4-win81.9"), Some(true));
        assert_eq!(is_newer("0.177.4", "0.177.4-win81.1"), Some(false));
        assert_eq!(is_newer("0.178.0-alpha.1", "0.177.4-win81.1"), None);
    }

    #[test]
    fn reads_versions_from_tags_and_urls() {
        assert_eq!(version_from_tag("rust-v0.177.4-win81.2"), Some("0.177.4-win81.2".to_string()));
        assert_eq!(version_from_tag("rust-v0.178.0-alpha.1"), None);
        assert_eq!(version_from_tag("v0.177.4"), None);
        assert_eq!(
            tag_from_release_url("https://github.com/ayanamiren/codex/releases/tag/rust-v0.177.4-win81.2"),
            Some("rust-v0.177.4-win81.2".to_string())
        );
        assert_eq!(tag_from_release_url("https://github.com/ayanamiren/codex/releases"), None);
    }

    #[test]
    fn current_version_uses_build_number() {
        assert!(current_version().ends_with(&format!("-win81.{WIN81_BUILD}")));
        assert!(parse_version(&current_version()).is_some());
    }

    #[test]
    fn old_exe_names() {
        let exe = Path::new("C:/tools/codex.exe");
        let candidates = old_exe_candidates(exe);
        assert_eq!(candidates[0], Path::new("C:/tools/codex.exe.old"));
        assert_eq!(candidates[1], Path::new("C:/tools/codex.exe.old.1"));
    }

    #[test]
    fn hex_is_lowercase() {
        assert_eq!(hex_lower(&[0x00, 0xab, 0xff]), "00abff");
        assert_eq!(hex_lower(&Sha256::digest(b"")), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    }

    #[test]
    fn swaps_files_and_keeps_old() {
        let dir = tempfile::tempdir().expect("tempdir");
        let exe = dir.path().join("codex.exe");
        std::fs::write(&exe, b"old").expect("write old");
        let new_path = dir.path().join("new.tmp");
        std::fs::write(&new_path, b"new").expect("write new");
        replace_exe(&exe, tempfile::TempPath::from_path(&new_path)).expect("replace");
        assert_eq!(std::fs::read(&exe).expect("read exe"), b"new");
        assert_eq!(std::fs::read(dir.path().join("codex.exe.old")).expect("read old"), b"old");
    }

    #[test]
    fn extracts_exe_from_zip() {
        let dir = tempfile::tempdir().expect("tempdir");
        let zip_path = dir.path().join("a.zip");
        {
            let file = std::fs::File::create(&zip_path).expect("create zip");
            let mut writer = zip::ZipWriter::new(file);
            writer
                .start_file(EXE_IN_ZIP, zip::write::SimpleFileOptions::default())
                .expect("start file");
            writer.write_all(b"MZ-test").expect("write entry");
            writer.finish().expect("finish zip");
        }
        let mut zip_file = std::fs::OpenOptions::new()
            .read(true)
            .open(&zip_path)
            .expect("open zip");
        let mut out = tempfile::tempfile().expect("out");
        let hash = extract_exe(&mut zip_file, &mut out).expect("extract");
        assert_eq!(hash, hex_lower(&Sha256::digest(b"MZ-test")));
    }
}
