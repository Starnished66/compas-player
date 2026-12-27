# DLNA receiver fixes

This branch fixes the DLNA/UPnP-AV receiver path (`dmrd` companion protocol) so
that controllers can:

- discover the renderer
- start playback
- see playback progress
- use play / pause / stop controls
- get correct title, artist, album and artwork for the cast track

## Root causes and fixes

### 1. Incomplete `dmrd` companion protocol

Affected file: `src/network/services/dlna_control.c`

The previous implementation:

- started `dmrd` before `/data/dmr_streamer` was bound, so `dmrd` could
  advertise itself but fail to reach its playback companion
- replied to `state@`, which the `dmrd` companion protocol does not expect;
  `dmrd` maintains its own transport state and expects `play`, `pause`, `stop`,
  `play_finish` and `set_position@<pos>@<dur>` on `/data/dmr_control`
- did not answer `get_position_info`, so controllers could not obtain progress
- did not NUL-terminate replies
- did not report `pause`, `play_finish` or seek/position state

Symptoms:

- some controllers showed `00:00` or retried continuously
- controllers connected and then disconnected while `dmrd` stayed in
  `TRANSITIONING`

Fix:

- bind and listen on `/data/dmr_streamer` before starting `dmrd`
- stop replying to `state@`
- answer `get_position_info` and NUL-terminate all replies
- add a `/data/dmr_control` client that reports `play`, `pause`, `stop`,
  `play_finish` and `set_position@<pos>@<dur>`
- complete pause / resume / stop / natural playback-end handling

### 2. `dmrd` started before Wi-Fi had an IPv4 address

The old code started `dmrd` immediately at boot. If the network interface had
not received an IPv4 address yet, `UpnpInit()` returned `-208` and was never
retried, leaving the renderer undiscoverable.

Fix:

- a dedicated supervisor thread waits for a real IPv4 address before starting
  `dmrd`
- stale `/data/dmr_control` and `/data/dlna_result.txt` files are removed first
- startup is validated via `/data/dlna_result.txt` and retried on failure
- all supervisor work runs on a worker thread instead of the LVGL thread

### 3. New cast did not reset the previous transport state

When a new `set_uri` arrived, the old code only cleared local flags. `dmrd`
remained in `PLAYING` / `PAUSED`, so:

- the controller's next `Play` was rejected with "Transition not allowed"
- the previous local track kept playing and still received play/pause control

Fix:

- on `set_uri`, send `stop` to `dmrd` synchronously
- stop the previous local audio without reporting a fake `play_finish`
- advance the download generation to cancel the previous download
- mark a new cast session
- report `PLAYING` optimistically on `play@` so a slow download does not make
  the controller give up early

### 4. Declared media type did not match the actual content

Some controllers wrap audio in an MP4 container, or serve FLAC under an `.mp3`
URL with `audio/mpeg`. The old code chose the saved extension from
`Content-Type` alone, so the file was opened with the wrong decoder.

Fix:

- sniff the downloaded file header first: `fLaC`, `ftyp`, `ID3` / MPEG sync,
  `RIFF`, `OggS`, `FORM`, `MAC `
- fall back to the URL extension / `Content-Type` when the header is
  inconclusive
- map `video/mp4` and `application/mp4` to `.mp4`

### 5. Files without embedded tags lost title and cover

Some controllers provide files without embedded tags or artwork, such as an
MP3 with an empty ID3 tag or a FLAC without a `PICTURE` block. The old code
used only embedded file metadata, so it showed the downloaded filename
`dlna_track.XX` or no cover.

Fix — a generic "file first, DLNA fills gaps" policy with no app- or
domain-specific rules:

- embedded title / artist / album / cover / lyrics always take priority
- DLNA `set_meta` `title`, `artist` and `album` are used only when the file
  does not provide them
- `albumarturi` is used only when the file has no embedded cover
- lyrics are never overridden by DLNA metadata; they still come only from
  embedded lyrics or a same-named `.lrc` file

## dmrd / rootfs scope

This PR changes only the Compas player side. It does not replace
`/usr/bin/dmrd` or firmware/rootfs packaging.

The companion fixes above assume a `dmrd` build that:

- uses the companion socket protocol on `/data/dmr_streamer` and
  `/data/dmr_control`
- serves a well-formed `description.xml`

Some Compas rootfs images ship a `dmrd` whose device description contains an
unbound `qq:` XML prefix (QPlay extensions). Strict XML parsers can reject that
description during discovery, so those controllers may still fail to discover
the renderer with that binary even after this PR is applied. Discovery through
such controllers needs a `dmrd`/rootfs update as well; the playback, state,
progress, media and metadata fixes in this PR are required once the renderer is
discovered. Testing was performed with a `dmrd` build that produces well-formed
XML.

## Verification

Regression on R1 hardware:

- the renderer is discoverable and starts playback from both a PC UPnP
  controller and a mobile cast app
- progress, pause/resume, stop and consecutive casts work
- tracks with different container formats and files without embedded tags or
  cover play correctly and display the controller-provided title and artwork
- enabling DLNA before and after Wi-Fi address acquisition starts the renderer
  correctly in both cases

## Known limitations

Playback still downloads the complete file before decoding:

- large or high-bitrate files take noticeably longer before audio starts
- the UI may still stutter while a large file is downloading; this is not
  addressed by this change
- true progressive playback needs a growing-file decode path similar to
  `growfile`; that is out of scope for this fix

## PR information

- Branch: `fix/dlna-receiver`
- Based on: `upstream/main` (`fdcc1442`)
- Commits:
  - `a1b5880f` DLNA: fix companion protocol, dmrd startup, media sniffing and metadata fallback
  - `94a9680f` docs: add DLNA receiver fix notes
  - `4e078807` DLNA: refresh controller cover after file metadata pass
  - `3d90e612` docs: note cover refresh after file metadata pass
  - `f520247b` DLNA: propagate controller album art through the download request
- Files:
  - `src/network/services/dlna_control.c`
  - `src/network/services/dlna_control.h`
  - `src/ui/application/gui_control_poll.c`
  - `src/ui/player/screen/gui_player_metadata.c`
  - `DLNA_RECEIVER_FIX.md`
