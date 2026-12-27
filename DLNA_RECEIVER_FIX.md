# DLNA receiver fix notes

This branch fixes the DLNA/UPnP-AV receiver path (`dmrd` companion) so that
controllers can discover the renderer, start playback, see position progress,
use play/pause/stop, and get title/artist/album/artwork that matches the cast
track.

## Root causes found

1. **Incomplete `dmrd` companion protocol** (`src/network/services/dlna_control.c`)
   - `dmrd` was started *before* `/data/dmr_streamer` was bound, so it could
     announce itself and then fail to reach its playback companion.
   - The companion replied to `state@`, but stock/Sonix companions do not;
     `dmrd` owns its transport state and expects `play`, `pause`, `stop`,
     `play_finish` and `set_position@<pos>@<dur>` over `/data/dmr_control`.
   - `get_position_info` was not answered, so controllers stayed at `00:00`.
   - Replies were not NUL-terminated (stock sends `strlen+1`).
   - `pause`, `play_finish` and `seek`/position reporting were missing.
   - Result: Bilibili showed `00:00` / retry, or connected and disconnected
     while `dmrd` stayed in `TRANSITIONING`.

2. **`dmrd` started before Wi-Fi had an IPv4 address**
   - `UpnpInit()` failed with error `-208` when DLNA was enabled during boot
     before `wlan0` got a lease. The old code never retried, so all discovery
     disappeared. A stale `/data/dmr_control` socket from a previous run could
     also swallow the first playback notifications.
   - Fix: a dedicated supervisor thread waits for a real IPv4 address, unlinks
     stale sockets, starts `dmrd -f "HiBy R1"`, checks `/data/dlna_result.txt`,
     and retries failed starts. It does not block the LVGL UI thread.

3. **UI-thread crash**
   - An intermediate attempt ran `getifaddrs()` / `killall` / daemon spawn from
     the LVGL poll every 500 ms; this could SIGSEGV the player.
   - Fix: all `dmrd` startup/retry work lives on a worker thread; the UI only
     consumes already-published state.

4. **New cast did not reset the old transport**
   - `set_uri` cleared only local flags. `dmrd` remained `PLAYING`/`PAUSED`, so
     the next `Play` was rejected with "Transition not allowed" (Bilibili
     retry), and the previous local track kept playing / receiving
     play-pause control.
   - Fix: on `set_uri`, synchronously send `stop` to `dmrd`, request a local
     audio stop without reporting a fake `play_finish`, cancel the previous
     download generation, and mark a new cast session. `play@` reports
     `PLAYING` optimistically so a slow download does not make the controller
     give up before audio starts.

5. **Controller content types did not match the actual media**
   - Bilibili sends audio tracks as MP4 with `Content-Type: video/mp4`; the old
     whitelist rejected them.
   - NetEase FLAC is served through `/mp3?filepath=...flac&decode=false` with
     `Content-Type: audio/mpeg`; it was saved as `.mp3` and decoded as MP3.
   - Fix: sniff the downloaded file header first (`fLaC`, `ftyp`, `ID3`/MPEG
     sync, `RIFF`, `OggS`, `FORM`, `MAC `), then fall back to URL/Content-Type.
     Add `video/mp4`/`application/mp4` to the extension mapping.

6. **Tagless downloads lost title/cover**
   - NetEase's standard-quality CDN MP3 has an empty ID3 tag (no title, no
     cover); some FLAC downloads also carry no embedded picture. The companion
     already receives `set_meta:title/artist/album/albumarturi` in the standard
     `dmrd` protocol.
   - Fix: embedded tags/cover/lyrics always win. The controller's `set_meta`
     fields fill only missing title/artist/album; `albumarturi` is fetched only
     when the file has no embedded cover. No app/domain-specific rules are
     used. Lyrics are never overridden.
   - The `set_meta:albumarturi:` prefix was being matched as 20 bytes instead
     of 21, producing a URL that began with `:` and always failed to decode;
     fixed to 21.
   - The `albumarturi` value was parsed into `pending_art` but never copied
     into the download request (`req->art`), then never into `ready_art`/
     `current_art`; the art URL therefore always reached the player as an
     empty string. Both copies are now wired, and `pending_art` is consumed on
     `play@` instead of being cleared on `set_uri` (metadata can arrive before
     the new URI).
   - The file metadata pass can dispatch a no-art result after the controller
     art URL was started (tagless MP3, no embedded FLAC picture). A cover
     refresh is now requested after each file metadata pass so that a missing
     embedded cover cannot clear the controller-provided artwork.

7. **Download contended with the UI**
   - The download already ran on a detached thread, but 30-40 MB FLAC downloads
     on the single-core R1 starved the LVGL loop.
   - Fix: the worker runs with `nice +10` and yields 1 ms per 128 KiB chunk.

## Rootfs note (not part of the source diff)

The stock Compas `dmrd` in the tested rootfs emits a device description with
an undeclared `qq:` prefix and QPlay tags, which strict XML parsers (used by
NetEase Cloud Music) reject. The tested firmware pairing uses the Sonix
`dmrd`/`libupnp` (same UPnP SDK 1.6.25) with `-f "HiBy R1"`, which produces a
well-formed description and is compatible with the companion protocol above.
The source fix here does not replace the `dmrd` binary.

## Verification

- UPnP `SetAVTransportURI` + `Play` from a PC controller with a real Bilibili
  MP4 (`Content-Type: video/mp4`): state becomes `PLAYING` immediately and
  `RelTime` advances.
- NetEase FLAC served as `.mp3`/`audio/mpeg`: header sniffed as `.flac`, audio
  plays, position advances.
- NetEase standard MP3: metadata/cover fallback displays controller metadata.
- Bilibili and NetEase from a phone: discovery, playback, play/pause, next
  track and progress all work with the Sonix `dmrd` rootfs pairing.
- Enabling DLNA before/after Wi-Fi and across a reboot no longer crashes the
  player or leaves `dmrd` permanently absent.

## Known limitation

Playback still downloads the complete file before decoding. Direct HTTP
streaming through Compas's existing URL playback path did not start audio for
MP3/FLAC/MP4 in testing. True progressive playback needs a growing-file
decoder path (the equivalent of Sonix's `growfile`); that is intentionally out
of scope for this fix.
