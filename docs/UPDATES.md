# Updates, What's New and fast downloads

## What's New

`resources/whatsnew/index.html` (with `style.css`) is a local page. The browser
opens it in place of the start page the first time each version runs:
after a new install and after every update, whoever installed it. The version
it was last shown for is `last_seen_version` in the profile's `settings.ini`.
Users can open it again from Help or Settings, or with `zepra://whatsnew`.

Rewrite the page for each release. Links on it can change settings:

| Link | Effect |
| :-- | :-- |
| `zepra://settings/fast-downloads/on` (`/off`) | Fast downloads on or off |
| `zepra://settings/auto-update/on` (`/off`) | Automatic updates on or off |
| `zepra://settings` | Opens the settings panel |

The browser accepts these links only from its own pages (`zepra://…` and the
What's New file). Web pages can't change settings with them.

## Updates

**NeolyxOS:** the App Store installs and updates Zepra. The browser makes no
update requests and its settings say so. A build counts as NeolyxOS when it is
compiled with `PLATFORM_NEOLYX`, or at run time when `/etc/os-release` has
`ID=neolyxos`.

**Other systems:** while "Update automatically" is on (the default), the
browser fetches a manifest when it starts and once a day after that:

```
ZEPRA_UPDATE_URL = https://zepra.ketivee.com/updates/{channel}.json   (CMake cache variable)
```

`{channel}` becomes the build channel (`ZEPRA_BUILD_CHANNEL`: stable, beta or
nightly). Setting `ZEPRA_UPDATE_URL` in the environment overrides it for one
run, which is how to test against a local server. A 404 counts as "up to
date", so nothing needs publishing until there is a release.

The manifest:

```json
{
  "version": "0.2.0-beta",
  "channel": "beta",
  "summary": "Faster pages and fast downloads",
  "notes_url": "https://zepra.ketivee.com/releases/0.2.0",
  "security": false,
  "packages": {
    "linux-x86_64":   { "url": "https://…/zepra-0.2.0-linux-x86_64",  "sha256": "<64 hex>", "size": 123456789 },
    "windows-x86_64": { "url": "https://…/zepra-0.2.0-windows.exe",   "sha256": "<64 hex>", "size": 123456789 },
    "macos-arm64":    { "url": "https://…/zepra-0.2.0-macos-arm64",   "sha256": "<64 hex>", "size": 123456789 }
  }
}
```

- `version` is compared with the running version. Numbers compare as numbers,
  and a plain release is newer than its pre-releases: `0.2.0` > `0.2.0-rc1` >
  `0.2.0-beta` > `0.2.0-alpha`.
- Package URLs must be `https://`. `sha256` is required, and a package that
  doesn't match it is deleted.
- A manifest with no entry for this platform means there is nothing to install.

When a newer version is listed, the package downloads through the download
engine (4 connections) into `<profile>/updates/`. Its checksum is then checked
and it is recorded in `updates/pending.ini`. The settings panel then shows
"Version X is ready – restart to update".

Installing it:

- Builds made with `-DZEPRA_SELF_UPDATE=ON` (packaged builds) swap a pending
  single-file package in on the next start. The old executable is kept as
  `<exe>.old`, then the new one starts and opens What's New. Only Linux
  implements this for now.
- Other builds, including developer builds (the default is `OFF`), only download
  and verify the package. "Show package" opens its folder, so a working build
  is never overwritten.

## Fast downloads

Settings → Downloads → Fast downloads (`fast_downloads`, off by default) and
Connections (`download_connections`: 2, 4, 8 or 16, default 8). When it's on,
a file whose server accepts ranges is fetched in 2 MiB pieces by that many
connections at once. Each piece is written at its own place in the `.part`
file, and a failed piece is retried up to 3 times. A server without ranges
still gets a single connection. When it's off, a download uses one connection
and fetches its pieces one after another.
