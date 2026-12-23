# Recovery mode (NeolyxOS Rescue)

NeolyxOS Rescue opens Zepra so you can read guides on the web while you repair
the system, the way Safari works in macOS Recovery. Start it with:

```bash
zepra_browser --recovery [URL | file]
```

The flag can come before or after the URL. `--` ends the options, so
`zepra_browser -- --recovery` opens a file named `--recovery`.

## What changes

| | Normal run | `--recovery` |
| :-- | :-- | :-- |
| Profile | `$ZEPRA_PROFILE_DIR`, else `$XDG_CONFIG_HOME/zepra`, else `~/.config/zepra` | A new folder `zepra-rescue-XXXXXX` (mode 0700) in `$TMPDIR` (an absolute path), else `/tmp`. It is deleted when the browser quits. |
| Settings, bookmarks, history, cookies, HSTS, HTTP cache, favicons, site permissions, zoom, crash log | In the profile | In the temporary folder |
| localStorage | `<config>/zepra/localStorage` | In the temporary folder |
| Downloads | `~/Downloads` (or the folder set in Settings) | The temporary folder's `Downloads`, deleted on quit. Move a file somewhere else before you close Zepra if you want to keep it. |
| Session restore, crash restore offer, What's New | On | Off. No session file is written. |
| Start page | Your `<config>/zepra/start` files, else the built-in page | Always the built-in page, with a "NeolyxOS Rescue" banner and help links |
| Window title | Zepra Browser | Zepra — NeolyxOS Rescue |
| Ketivee account sign-in | Kept in the profile | Kept in the temporary folder, so you are signed out when Zepra quits |
| Extensions entry in the app menu | Shown | Hidden |
| Updates (check, download, install) | On | Off. The Settings panel has no Updates section. |
| Saving passwords | The password vault is not wired into the browser yet | Never: `Recovery::passwordSavingAllowed()` is false |
| TLS certificate checks | On | On, the same as a normal run |

`ZEPRA_PROFILE_DIR` is ignored in recovery mode, and nothing is read from or
written to the real profile. If the temporary folder cannot be made, the browser
prints why and exits with status 1 instead of falling back to the real profile.

## Quitting and cleanup

The folder is deleted on a normal quit, and also on SIGTERM, SIGINT or SIGHUP,
which make recovery mode quit cleanly (a second signal ends the process at
once). If the browser crashes or is killed with SIGKILL, the folder stays
behind. The next recovery run deletes leftover `zepra-rescue-*` folders that
belong to the same user and whose process is no longer running. NeolyxOS Rescue
can also clear its temporary directory itself.

## Changing the help links

The banner's links are the `kHelpLinks` list in
`source/integration/recovery_mode.hpp`. It is the only list of them.

## Code

- `source/integration/recovery_mode.{hpp,cpp}`: the command line, the temporary
  profile, the rules above and the banner.
- `UserData::setTemporaryProfile()` in `source/integration/user_data.cpp`
  points `profileDir()` and `defaultDownloadDir()` at the temporary folder.
- `test/recovery_mode_test.cpp` (`ctest -R RecoveryModeTests`) checks that the
  profile resolver returns a fresh temporary folder, that writes do not touch
  the real profile, and that the folder is deleted.
