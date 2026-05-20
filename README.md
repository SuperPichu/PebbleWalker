# PebbleWalker

A thin client for the [PocketWalker](https://github.com/SuperPichu/pocketwalker) emulator that runs on Pebble Time (basalt),
Pebble 2 Duo (flint), and Pebble Time 2 (emery).

The watch itself is **not** running the emulator. The full PocketWalker emulator
runs on a host machine (`pocketwalker-server`) and exposes an HTTP API. The
watch app pulls 96×64 framebuffers from the phone — which bridges PebbleKit JS
to HTTP — and forwards button presses the other direction.

```
+----------+   AppMessage   +-------------+   HTTP   +-----------------------+
|  Pebble  | <------------> | Phone (JS)  | <------> | pocketwalker-server   |
| (this)   |   (frame /     |  bridge     |          | (runs the H8/300H     |
|          |    buttons)    |             |          |  PocketWalker core)   |
+----------+                +-------------+          +-----------------------+
```

## 1. Build and run the server

The server lives in `../server` and links against the existing emulator core,
so you'll need the usual desktop toolchain (CMake, a C++23 compiler).

```sh
cd ../server
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
./build/release/pocketwalker-server path/to/pokewalker.bin --port 8080
```

Or via the top-level helper:

```sh
../build.sh --server
./release/pocketwalker-server path/to/pokewalker.bin
```

Server flags:

| flag | default | meaning |
|---|---|---|
| `rom` (positional) | required | ROM image (`0xC000` bytes). |
| `--save PATH` | `<rom>.sav` | EEPROM save file; loaded on start, written on shutdown + every `--save-interval` seconds. |
| `--host ADDR` | `0.0.0.0` | Address to bind on. |
| `--port N` | `8080` | TCP port. |
| `--save-interval SEC` | `30` | Autosave interval. `0` disables periodic saves. |

The server must be reachable from your phone, so use the LAN address of the
host machine (not `localhost`) when configuring the watch app.

## 2. Build and install the watch app

```sh
pebble build
pebble install --emulator emery        # or --phone <ip>
```

`targetPlatforms` in `package.json` is set to `basalt`, `flint`, `emery`.
Smaller platforms (aplite, chalk, diorite, gabbro) are *not* supported — they
either don't have the screen real-estate for a usable display or lack the RAM
headroom we want for the framebuffer.

## 3. Configure the server URL on the phone

After installing, open the Pebble mobile app → PebbleWalker → Settings, and
enter the server URL (e.g. `http://192.168.1.42:8080`). The URL is stored in
phone-side localStorage and used by the JS bridge.

## Controls

| Pebble button | PocketWalker button |
|---|---|
| UP            | LEFT                |
| SELECT        | CENTER              |
| DOWN          | RIGHT               |
| BACK          | exits the app       |

Press and release are sent separately, so hold-down behaviours (fast-mode etc.)
work as expected.

## HTTP protocol

The server exposes the following endpoints; the JS bridge speaks them, but you
can also drive the emulator from `curl` for debugging.

### `GET /frame`

Returns `application/octet-stream`, 1538 bytes:

| offset | size | meaning |
|---|---|---|
| 0 | 1 | flags (bit 0 = power-save) |
| 1 | 1 | contrast |
| 2 | 1536 | 96×64 framebuffer, 2 bits/pixel packed MSB-first, row-major |

### `POST /button`

Body is one of:

```
L_PRESS / L_RELEASE / L_CLICK
C_PRESS / C_RELEASE / C_CLICK
R_PRESS / R_RELEASE / R_CLICK
```

### `GET /status`

Returns small JSON: `{"power_save":false,"contrast":20,"page_offset":0}`.

### `POST /pause`

Body `1` / `true` pauses the emulator; anything else resumes.

## Notes on performance

- The watch pulls frames lazily: it sends a `Ready` AppMessage, the JS bridge
  hits `GET /frame`, then pushes the result back via AppMessage. The next
  request only fires after the previous frame is drawn, so frame rate
  auto-throttles to the round-trip time of your network.
- Frame draw uses run-length-encoded `graphics_fill_rect` per row, scaled to
  the largest integer multiple of 96×64 that fits the display (emery → 2×,
  basalt/flint → 1×, centred with black padding).
- Inbox is sized at 2 KB to hold a frame + small dict overhead in one message.
