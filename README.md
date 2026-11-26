# clip

`clip` is a scriptable clipboard history daemon for Linux desktops running Xorg. It runs in your X session without a visible window and stores each copy, including all the available representations, under one stable SQLite ID.

## Install

Build on Arch Linux with a C11 compiler, Make, pkg-config, SQLite (3.31 or newer), Xlib, and XFixes. Python 3, Xvfb, xauth, and xclip are only used for tests.

```sh
sudo pacman -S base-devel sqlite libx11 libxfixes
make
sudo make clean install
```

Use `make PREFIX="$HOME/.local" clean install` to install in your home directory. Both methods install the executable, the `clip-launch` workflow, `clip(1)`, `clip.ini(5)`, and the zsh completion. If needed, add the prefix's `share/zsh/site-functions` to `fpath` before running `compinit`.

The release installer downloads a static Linux executable, verifies the published SHA-256 checksums, and installs the workflow, man pages, and completion. Run it again to upgrade, or pass a tag such as `v0.2.0` to pin a version.

```sh
curl -fsSLO https://raw.githubusercontent.com/mattmezza/clip/main/install.sh
sh install.sh
```

The installer uses `~/.local` by default. Add `~/.local/bin` to your `PATH`. Set `PREFIX` for another destination. Restart the daemon after upgrading.

## Run

Run `clip daemon` in the foreground to keep it under a session supervisor, or add this before the final window manager command in `~/.xinitrc`.

```sh
clip daemon &
```

Start it with your session's `DISPLAY`, `XAUTHORITY` when required, and `XDG_RUNTIME_DIR`. If you use another clipboard history daemon, remove it from your session startup to avoid collecting the same copies twice.

## CLI

```sh
printf '%s' ciao | clip                   # Save and own CLIPBOARD
clip                                     # Print the live CLIPBOARD
id=$(clip push < notes.txt)               # Save without changing CLIPBOARD
clip copy --type image/png < image.png    # Save and own CLIPBOARD
clip list --json                         # Inspect history metadata
clip get "$id" --type text/plain         # Write the saved bytes
clip restore "$id"                       # Publish every saved format
clip delete "$id"                        # Delete one saved clip
clip clear                               # Delete the entire saved history
```

With no arguments, a pipe or file on stdin implies `copy`. A terminal, closed stdin, or `/dev/null` implies a live clipboard read, including when stdout is piped. Live reads prefer plain text, then a URI list, then the first usable format offered. To force a read in a shell with redirected stdin, use `clip </dev/null`. The default input format is `text/plain;charset=utf-8`. The `get` command tries the exact saved name first and recognizes equivalent UTF-8 plain-text targets.

Both `get` and the live read write bytes without adding a newline. `push` prints the new ID. `copy` and `restore` are silent on success. Diagnostics go to stderr and errors return a nonzero status.

`delete` and `clear` ask for confirmation in a terminal. Press Enter to cancel, or enter `y` to confirm. Pass `-y` or `--yes` to skip the prompt, including when scripting. These commands act on saved history while the daemon is running. You can still paste the current clipboard, and future copies will still be recorded.

### Pick a clip

```sh
clip list --menu | dmenu -p Clipboard | clip restore --from-menu
```

Menu rows contain a stable ID, a tab, and a single-line preview. An empty selection cancels successfully. After choosing a clip, paste normally in the receiving app.

For [Launch](https://github.com/mattmezza/launch), add or update this section in `${XDG_CONFIG_HOME:-$HOME/.config}/launch/config.ini`.

```ini
[workflow Clip]
keywords=clipboard history copy paste restore clear delete
command=clip-launch
```

Select a saved clip to restore it, or choose **Delete one saved clip…** or **Clear clipboard history…**. Both deletion actions open a confirmation picker with **Cancel** as the first choice.

Bind the workflow in `sxhkdrc`, then reload sxhkd.

```sxhkd
mod4 + v
    launch workflow Clip
```

## Configure

Copy [config.ini](config.ini) to `$XDG_CONFIG_HOME/clip/config.ini`, or to `~/.config/clip/config.ini` when the variable is unset. Restart the daemon after changes. Supported settings and defaults are below. Each setting takes one value per line. Lines starting with `#` or `;` are comments.

| Section | Key | Default | Behavior |
| --- | --- | --- | --- |
| `[history]` | `max_entries` | `500` | Keep at most this many entries (1–100,000). |
| `[history]` | `max_bytes` | `134217728` | Keep the newest prefix of entries within this total payload budget. |
| `[capture]` | `clipboard` | `true` | Watch X11 CLIPBOARD for new copies. |
| `[capture]` | `primary` | `false` | Also watch X11 PRIMARY. Restores always publish to CLIPBOARD. |
| `[capture]` | `max_entry_bytes` | `67108864` | Bound one capture or CLI input to this many bytes (maximum 536870912). The history byte limit also applies. |
| `[capture]` | `timeout_ms` | `5000` | Allow this many milliseconds to capture an offer (1–60,000). |
| `[capture]` | `exclude_formats` | empty | Omit matching targets from automatic history. |
| `[capture]` | `exclude_offers` | empty | Skip automatic history when any offered target matches. |
| `[paths]` | `database` | `$XDG_STATE_HOME/clip/history.sqlite3` | Override with an absolute path. The default state directory is `~/.local/state`. |
| `[paths]` | `socket` | `$XDG_RUNTIME_DIR/clip/clip.sock` | Override with an absolute path. Required if no runtime directory is set. |

Exclusions are comma-separated, case-sensitive shell globs such as `image/*,application/x-example`. Clip skips offers advertising sensitive markers such as `x-kde-passwordManagerHint`. Apps need to advertise a recognized marker for automatic detection. X11 clipboard access follows the permissions of the X session. History contains plaintext bytes with a user-private database and socket, and payloads stay out of diagnostics.

Clip handles X11 selection targets with portable byte representations, including UTF-8 and legacy text, HTML, encoded images, file URI lists, cut/copy metadata, and custom formats. File clips preserve references exactly, so the files must still be available when pasted. X11 protocol targets, server-local resource handles such as PIXMAP, and targets the owner refuses are omitted. If the owner changes during capture, the transfer is discarded. An entry published by `copy` or `restore` stays on CLIPBOARD while clip owns it. External copies are saved to history once their transfer finishes and remain available through `restore` after the source app exits.

Storage uses `clips` for entry metadata and `formats` for one BLOB per representation. Listing uses metadata columns, and insertion and eviction commit together. The byte budget measures stored payload lengths. SQLite can retain allocated pages for reuse as entries are evicted.

## Unix socket protocol v1

Open a Unix stream connection to the configured socket for one request and one response. The service checks the peer UID. Client and server use a 24-byte header followed by the named fields below. Integers are unsigned and big-endian.

| Bytes | Request | Response |
| --- | --- | --- |
| 0–3 | ASCII `CLP1` | ASCII `CLP1` |
| 4 | Operation | Status |
| 5 | Zero | Body kind |
| 6–7 | Format name length | Zero |
| 8–15 | Entry ID or zero | Entry ID or zero |
| 16–23 | Payload length | Body length |

A request has exactly the specified number of UTF-8 format name bytes (maximum 1024), then the payload bytes, with no terminator. A response has exactly the specified number of body bytes. The connection closes after the response.

| Operation | Value | Request fields after operation | Success response |
| --- | --- | --- | --- |
| Push | 1 | Format name and payload | Saved ID |
| Copy | 2 | Format name and payload | Saved ID |
| List | 3 | All zero | JSON metadata |
| Menu | 4 | All zero | UTF-8 menu rows |
| Get | 5 | ID and format name | ID and binary payload |
| Restore | 6 | ID | Restored ID |
| Read | 7 | All zero | Current CLIPBOARD bytes |
| Clear | 8 | All zero | Empty response |
| Delete | 9 | ID | Deleted ID |

Set unused fields to zero. A nonzero ID is an integer in the range 1 to 2⁶³−1. Zero-length payloads are supported. Body kinds are 0 (absent), 1 (UTF-8 JSON), 2 (binary), 3 (UTF-8 menu lines), and 4 (UTF-8 error diagnostic). Status values are 0 (success), 1 (invalid request), 2 (missing entry or format), 3 (operation failed), and 4 (clipboard unavailable). For wide X11 properties, get returns packed little-endian 16- or 32-bit elements. The backend stores their wire type and width for restoration.

Clear and Delete take effect immediately. API clients handle confirmation before sending a request. A Clear request succeeds on empty history. Delete returns status 2 for an unknown ID.

A List response is a newest-first array of objects with numeric `id`, `created_at` (Unix milliseconds) and `size` (total payload bytes), strings `source` and `preview`, and a `formats` array of `{"type": "format name", "size": 42}` objects. The source is `clipboard`, `primary`, `push`, or `copy`.

## Test and release

```sh
make check
make release name=v0.1.0
```

`make check` starts its own Xvfb display and temporary history. For a release, commit `VERSION`, push the release commit to `origin/main`, and run the release target with an authenticated `gh`. GitHub Actions builds and tests static Linux binaries for x86-64 and AArch64 and attaches the binaries, checksums, and support archives to the GitHub Release.

Clip is MIT-licensed. See [LICENSE](LICENSE).
