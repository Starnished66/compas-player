# Finding your way around the code

One program, `compas_player`, does everything: it plays the music, draws the screen and talks to the hardware. It is written in C on top of [LVGL](https://lvgl.io). A second, small program in `bootloader/` starts it.

## Folders

| Folder | What is in it |
| --- | --- |
| `app/` | `main.c`: startup and the main loop |
| `audio/` | Playback engine, decoders, effects, sound output |
| `library/` | Music database, tags, covers, playlists, file browsing |
| `network/` | Wi-Fi, Bluetooth, HTTP, streaming services, remote control |
| `hardware/` | Buttons, battery, screen light, USB |
| `core/` | Settings, themes, updates, storage, helpers everyone uses |
| `ui/` | Every screen and widget |
| `plugins/` | Runs the Lua plugins and gives them their functions |
| `bootloader/` | The program that starts the player, and the boot menu |

A `*_internal.h` header is only for the files next to it. Other folders use the plain header.

## How it runs

- **UI thread.** `main_loop_pass()` in `app/main.c` reads touch and buttons, runs timers, draws, then sleeps until something happens. Only this thread may touch LVGL objects or Lua, or change settings.
- **Audio thread.** `audio_thread_func()` in `audio/engine/audio.c` decodes, applies effects and writes to the output, one chunk at a time. Other threads talk to it only through the functions in `audio.h`.
- **Workers.** Anything slow (card, network, covers) runs in its own thread at low priority, see `core/process/worker_thread.h`. A worker stores its result, calls `worker_notify_ui()`, and the UI thread picks it up.

Never read the card or the network from the UI thread, and never make the audio thread wait for either.

## Where things go

- **A new file:** add it to `sources.mk`.
- **A setting:** field in `core/persistence/settings.h`, load and save in `settings.c`, and an entry in `settings_reg_*.c` if the remote app may change it.
- **A screen:** build it with the rows, headers and popups in `ui/widgets/builders/screen_builders.h`.
- **Text on screen:** wrap it in `TR("...")`. English is the key; translations live in `ui/text/i18n/`.
- **A plugin function:** `plugins/bindings/`, and raise `PLUGIN_API_VERSION` once per release.
- **Another device:** see [DEVICE_PORTING.md](../scripts/tools/DEVICE_PORTING.md).
- **Changes to other people's libraries:** as a patch in `patches/`, never by hand.

## Keeping it readable

Every build runs `make check`, which stops when a function passes 100 lines, code nests deeper than 5 levels, a file passes 1,500 lines, or a `.c` file declares something that belongs in a header. Split the code instead of raising the limit.

Before writing a helper, search for it: time is in `core/time/monotonic.h`, running programs in `core/process/subprocess.h`, checksums and safe syncing in `core/files/file_integrity.h`.

Comments say why, not what.
