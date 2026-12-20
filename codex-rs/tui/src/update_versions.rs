// Codex for Win8.1: releases are published as `rust-v<x.y.z>-win81.<N>` on
// ayanamiren/codex. The update check compares (x, y, z, N); a plain upstream
// version such as "0.177.4" counts as N = 0.

/// Win8.1 build number of this binary; bump it together with the release tag
/// `rust-v<CARGO_PKG_VERSION>-win81.<WIN81_BUILD>`. Keep it equal to the copies in
/// codex-rs/cli/src/win81_self_update.rs and codex-rs/cli/src/doctor/updates.rs.
#[cfg_attr(debug_assertions, allow(dead_code))]
pub(crate) const WIN81_BUILD: u64 = 1;

/// Page users are sent to when a newer Win8.1 build exists.
#[cfg_attr(debug_assertions, allow(dead_code))]
pub(crate) const WIN81_RELEASES_URL: &str = "https://github.com/ayanamiren/codex/releases/latest";

/// Version of this binary in the same form as the release tags, e.g. "0.177.4-win81.1".
#[cfg_attr(debug_assertions, allow(dead_code))]
pub(crate) fn current_win81_version() -> String {
    format!("{}-win81.{WIN81_BUILD}", crate::version::CODEX_CLI_VERSION)
}

#[cfg(any(not(debug_assertions), test))]
pub(crate) fn is_newer(latest: &str, current: &str) -> Option<bool> {
    match (parse_version(latest), parse_version(current)) {
        (Some(l), Some(c)) => Some(l > c),
        _ => None,
    }
}

#[cfg(any(not(debug_assertions), test))]
pub(crate) fn extract_version_from_latest_tag(latest_tag_name: &str) -> anyhow::Result<String> {
    latest_tag_name
        .trim()
        .strip_prefix("rust-v")
        .filter(|version| parse_version(version).is_some())
        .map(str::to_owned)
        .ok_or_else(|| anyhow::anyhow!("Failed to parse latest tag name '{latest_tag_name}'"))
}

#[cfg(any(not(debug_assertions), test))]
pub(crate) fn is_source_build_version(version: &str) -> bool {
    matches!(parse_version(version), Some((0, 0, 0, _)))
}

/// Older daemons treat the preference as unconditional. Source builds have no release order.
pub(crate) fn daemon_supports_search_mcp(client: &str, server: Option<&str>) -> bool {
    let Some(server) = server else {
        return false;
    };
    if client == "0.0.0" {
        return server == client;
    }
    match (
        semver::Version::parse(client),
        semver::Version::parse(server),
    ) {
        (Ok(client), Ok(server)) => server.cmp_precedence(&client).is_ge(),
        _ => false,
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum ServerVersionNoticeKind {
    Older,
    Different,
}

/// Stable clients compare release precedence. Prerelease clients only order versions
/// within the same release line; local builds and other release lines compare identity.
pub(crate) fn server_version_notice_kind(
    client: &str,
    server: &str,
) -> Option<ServerVersionNoticeKind> {
    let client = semver::Version::parse(client).ok()?;
    let server = semver::Version::parse(server).ok()?;
    let client_release = (client.major, client.minor, client.patch);
    let server_release = (server.major, server.minor, server.patch);
    let client_is_local = client_release == (0, 0, 0) || !client.build.is_empty();
    if client_is_local || (!client.pre.is_empty() && client_release != server_release) {
        return (client != server).then_some(ServerVersionNoticeKind::Different);
    }
    (server.build.is_empty() && server_release != (0, 0, 0) && client > server)
        .then_some(ServerVersionNoticeKind::Older)
}

/// Parses "x.y.z" or "x.y.z-win81.N" into (x, y, z, N); anything else
/// (upstream prereleases, build metadata, extra components) is rejected.
#[cfg(any(not(debug_assertions), test))]
fn parse_version(v: &str) -> Option<(u64, u64, u64, u64)> {
    let v = v.trim();
    let (release, build) = match v.split_once('-') {
        Some((release, suffix)) => (release, suffix.strip_prefix("win81.")?.parse::<u64>().ok()?),
        None => (v, 0),
    };
    let mut iter = release.split('.');
    let maj = iter.next()?.parse::<u64>().ok()?;
    let min = iter.next()?.parse::<u64>().ok()?;
    let pat = iter.next()?.parse::<u64>().ok()?;
    if iter.next().is_some() {
        return None;
    }
    Some((maj, min, pat, build))
}

#[cfg(test)]
mod tests {
    use super::*;
    use pretty_assertions::assert_eq;

    #[test]
    fn search_mcp_requires_a_compatible_daemon() {
        for (client, server, expected) in [
            ("0.9.0", Some("0.9.0"), true),
            ("0.9.0", Some("0.10.0"), true),
            ("0.10.0", Some("0.9.0"), false),
            ("0.10.0", Some("0.10.0-alpha.1"), false),
            ("0.10.0", Some("unknown"), false),
            ("0.10.0", None, false),
            ("0.0.0", Some("0.0.0"), true),
            ("0.0.0", Some("0.10.0"), false),
        ] {
            assert_eq!(
                daemon_supports_search_mcp(client, server),
                expected,
                "{client} / {server:?}"
            );
        }
    }

    #[test]
    fn extracts_version_from_latest_tag() {
        assert_eq!(
            extract_version_from_latest_tag("rust-v1.5.0").expect("failed to parse version"),
            "1.5.0"
        );
    }

    #[test]
    fn latest_tag_without_prefix_is_invalid() {
        assert!(extract_version_from_latest_tag("v1.5.0").is_err());
    }

    #[test]
    fn prerelease_version_is_not_considered_newer() {
        assert_eq!(is_newer("0.11.0-beta.1", "0.11.0"), None);
        assert_eq!(is_newer("1.0.0-rc.1", "1.0.0"), None);
    }

    #[test]
    fn plain_semver_comparisons_work() {
        assert_eq!(is_newer("0.11.1", "0.11.0"), Some(true));
        assert_eq!(is_newer("0.11.0", "0.11.1"), Some(false));
        assert_eq!(is_newer("1.0.0", "0.9.9"), Some(true));
        assert_eq!(is_newer("0.9.9", "1.0.0"), Some(false));
    }

    #[test]
    fn extracts_win81_version_from_latest_tag() {
        assert_eq!(
            extract_version_from_latest_tag("rust-v0.177.4-win81.2").expect("failed to parse version"),
            "0.177.4-win81.2"
        );
        assert!(extract_version_from_latest_tag("rust-v0.177.4-alpha.1").is_err());
    }

    #[test]
    fn win81_build_number_is_compared() {
        assert_eq!(parse_version("0.177.4-win81.2"), Some((0, 177, 4, 2)));
        assert_eq!(is_newer("0.177.4-win81.2", "0.177.4-win81.1"), Some(true));
        assert_eq!(is_newer("0.177.4-win81.1", "0.177.4-win81.1"), Some(false));
        assert_eq!(is_newer("0.177.5-win81.1", "0.177.4-win81.9"), Some(true));
        assert_eq!(is_newer("0.177.4-win81.1", "0.177.4"), Some(true));
        assert_eq!(is_newer("0.177.3-win81.5", "0.177.4-win81.1"), Some(false));
        assert_eq!(is_newer("0.177.4-win81.x", "0.177.4-win81.1"), None);
    }

    #[test]
    fn current_win81_version_matches_release_tag_form() {
        let current = current_win81_version();
        assert_eq!(
            parse_version(&current).map(|(_, _, _, build)| build),
            Some(WIN81_BUILD)
        );
        assert!(WIN81_RELEASES_URL.starts_with("https://github.com/ayanamiren/codex/"));
    }

    #[test]
    fn source_build_version_is_not_checked() {
        assert!(is_source_build_version("0.0.0"));
        assert!(is_source_build_version("0.0.0-win81.1"));
        assert!(!is_source_build_version("0.1.0"));
    }

    #[test]
    fn whitespace_is_ignored() {
        assert_eq!(parse_version(" 1.2.3 \n"), Some((1, 2, 3, 0)));
        assert_eq!(is_newer(" 1.2.3 ", "1.2.2"), Some(true));
    }

    #[test]
    fn stable_clients_only_warn_for_older_releases() {
        for (client, server, expected) in [
            ("0.152.1", "0.152.0", Some(ServerVersionNoticeKind::Older)),
            ("0.153.0", "0.152.1", Some(ServerVersionNoticeKind::Older)),
            (
                "0.153.0",
                "0.153.0-alpha.10.1",
                Some(ServerVersionNoticeKind::Older),
            ),
            (
                "0.156.0",
                "0.155.0-alpha.12",
                Some(ServerVersionNoticeKind::Older),
            ),
            ("0.153.0", "0.153.0", None),
            ("0.153.0", "0.154.0", None),
            ("0.153.0", "0.154.0-alpha.1", None),
            ("0.153.0", "0.0.0", None),
            ("0.153.0", "0.0.0-alpha.1", None),
            ("0.153.0", "0.152.0+dev", None),
        ] {
            assert_eq!(server_version_notice_kind(client, server), expected);
        }
    }

    #[test]
    fn prerelease_clients_compare_within_the_same_release_line() {
        for (newer, older) in [
            ("0.155.0-alpha.23", "0.155.0-alpha.22"),
            ("0.155.0-alpha.24", "0.155.0-alpha.23"),
            ("0.153.0-alpha.10", "0.153.0-alpha.9"),
            ("0.153.0-alpha.10.1", "0.153.0-alpha.9.2"),
            ("0.153.0-alpha.10.10", "0.153.0-alpha.10.9"),
            ("0.153.0-alpha.10.1", "0.153.0-alpha.10"),
            ("0.155.0", "0.155.0-alpha.23"),
        ] {
            assert_eq!(
                server_version_notice_kind(newer, older),
                Some(ServerVersionNoticeKind::Older)
            );
            assert_eq!(server_version_notice_kind(older, newer), None);
            assert_eq!(server_version_notice_kind(newer, newer), None);
        }
    }

    #[test]
    fn prerelease_clients_on_other_release_lines_and_local_clients_warn_for_mismatches() {
        for (client, server) in [
            ("0.155.0-alpha.23", "0.156.0"),
            ("0.155.0-alpha.12", "0.154.0"),
            ("0.0.0", "0.153.0"),
            ("0.0.0", "0.153.0-alpha.10"),
            ("0.153.0+dev", "0.153.0"),
            ("0.153.0-alpha.10", "0.0.0"),
        ] {
            assert_eq!(
                server_version_notice_kind(client, server),
                Some(ServerVersionNoticeKind::Different)
            );
            assert_eq!(server_version_notice_kind(client, client), None);
        }
    }

    #[test]
    fn unknown_or_malformed_versions_do_not_produce_notices() {
        for version in [
            "unknown",
            "dev",
            "0.0.0.0",
            "0.153",
            "0.153.0.1",
            " 0.153.0",
            "+0.153.0",
            "0.0153.0",
            "0.153.0-alpha.01",
            "0.153.0-alpha..1",
        ] {
            for release in ["0.153.0", "0.153.0-alpha.10", "0.0.0"] {
                assert_eq!(server_version_notice_kind(version, release), None);
                assert_eq!(server_version_notice_kind(release, version), None);
            }
        }
    }
}
