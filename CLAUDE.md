# Chiharu

PlayStation Remote Play client for Nintendo Switch homebrew (`.nro`), built
on the chiaki-ng core. The name is 千春, "a thousand springs", a counterpart
to Chiaki (千秋, "a thousand autumns").

References: Chiaki's Switch port and Akira. This project aims for a client
that is simple to use and modular inside.

## Main premise

**The lowest possible latency and the smoothest possible playback.**

This wins every trade-off. A feature, a visual effect or a convenience that
adds input or video latency, or causes stutter, during a stream doesn't go in
or must be optional and off by default. The UI must cost nothing while
streaming.

Known latency sources on Switch, to keep in mind from day one:

- Input: Bluetooth controllers report less often than rail-attached Joy-Cons
  (handheld). Reading input once per rendered frame adds up to a frame of
  delay on top; input should be read and sent on its own thread, not tied to
  the render loop.
- Radio: Bluetooth and 2.4 GHz Wi-Fi share the Switch's radio. Recommend
  5 GHz Wi-Fi to users.
- Video: every queued frame (decode or present) adds a frame of delay. Keep
  queues at the minimum and present as soon as a frame is decoded.

## Agreed decisions

- **Written from scratch.** Other Switch clients are useful references for
  how the hardware behaves; no code is copied from them.
- **Default branch: `master`**, never `main`.
- **borealis renders with deko3d, not OpenGL.** Measured with the same UI:
  ~28 vs ~142 MiB of heap, faster start, smaller `.nro`; no visible
  difference. deko3d is also the Switch's native GPU API, the likely base
  for presenting video.
- **License: AGPLv3**, because the core is AGPLv3. Source stays public.
- **Third-party code lives under `library/` as git submodules**
  (`library/borealis`, `library/libchiaki-core`, `library/qrcodegen`,
  `library/lwip`).
- **libchiaki-core is an upstream submodule and is never patched.** Updating
  it means moving the submodule and adapting to API changes. If something is
  missing, send it upstream or solve it with the core's providers.
  Pinned at `b5d8125`: from `186d35d` on, `aia_chain_mbedtls.cpp` calls a
  private method and the Switch build fails. Move forward once upstream
  fixes it.
- **Switch dependencies of the core come prebuilt from
  `chiaki-ng/native-deps`** (pinned release and sha256 in
  `scripts/fetch-deps.sh`, unpacked into `deps/nx`, gitignored). devkitPro's
  `switch-curl` is too old (7.69; the core needs 7.86+ with WebSocket). Not
  installed into `/opt/devkitpro`, so devkitPro's own packages stay intact.
- **PSN sign-in by QR code** (the core's `sign_in_with_qr`): the user
  approves on a phone, no typing. It yields the account id pairing needs
  and, later, play over the internet. Typing an account id by hand was
  ruled out as poor UX.
- **Consoles and users persist as text records on the SD card** through the
  core's `RecordStore` (`engine/stores.cpp`), under
  `sdmc:/switch/chiharu`. Pairing keys and PSN tokens are stored in the
  clear: Switch homebrew has no keychain, so the SD card is the trust
  boundary, as for other Switch clients.
- **QR codes are drawn with nayuki's qrcodegen** (`library/qrcodegen`, MIT,
  C file only): tiny, no dependencies.
- **Controller mapping is positional**, as a PlayStation player expects
  the buttons: B = cross, A = circle, Y = square, X = triangle; + = Options,
  − = Create; ZL/ZR are full L2/R2.
- **L + R + L3 + R3 opens the stream menu** (as in chiaki-ng on desktop):
  keep playing, PS button short (control center), PS held (home screen),
  disconnect, rest mode. While it is open the console sees an idle
  controller. The PS button lives there because the Switch has no button
  to spare: Home never reaches an app (it can only be blocked), and of
  Capture only short presses are reported, without their length.
  Capture keeps taking screenshots. Games don't read PS anyway. Buttons
  still held when the menu closes reach the console only once released
  and pressed again (A picking an item isn't sent as circle).
- **Stream audio: stereo requested from the console**, Opus decoded by
  the core's decoder on the session thread (cheap, saves a hand-off) and
  played through audren with a short capped queue: playback waits for
  two 10 ms packets after running dry, and drops past five queued, so
  delay can't build up. (Four dropped 10-24 packets every 5 s at 1080p
  on a busy network.)
- **Motion is the DualSense's**: handheld, Pro Controller or the right
  Joy-Con of a pair, mapped so the screen lying face up is the DualSense
  lying flat; the core's MotionTracker fuses orientation. Sends where only
  motion changed are capped at 100 Hz: at the sensors' 200 Hz they made
  audio arrive late over Wi-Fi.
- **A virtual touchpad on the touch screen** (handheld): a 640x320 area
  at the top centre is the whole touchpad, and a 640x80 bar under it
  clicks it, alone or with a finger on the area (the screen senses no
  pressure, so a click needs its own place; like a ThinkPad's TrackPoint
  buttons). A finger keeps the role of the area it landed on; elsewhere
  touches are ignored, so a grip on the edges sends nothing. Both areas
  are drawn as a shade for a moment after each touch, nothing otherwise.
- **Vibration on the HD rumble**, in four levels (off, low 25%, mid 45%,
  high 70%; low by default): the Switch's actuators are stronger than a
  DualSense's, and full scale felt too strong. Rumble (PS4 games) is a
  steady level per side; haptics (PS5 games, 3 kHz audio) become their
  loudness every 5 ms, played at most 100 ms behind.
- **Frame pacing is a setting, on by default.** Off, the newest
  picture is drawn at each screen refresh and an older one never shown
  is dropped: least delay, but when two pictures land in one refresh
  (Wi-Fi bursts, and the console's 60 fps drifting against the screen's
  60 Hz) a frame is skipped, up to ~10 a second. On, pictures are shown
  one per refresh in order: no skips, up to a refresh (~10 ms measured)
  more delay; a second picture left waiting half a second is dropped so
  it can't stay a frame behind. On by default, decided against the
  premise's usual call: skipped frames showed more than ~10 ms of delay,
  so here smoothness wins.
- **Stream stats** (in-stream menu, saved; off by default): labelled
  lines for the picture (size, fps, codec, Mbps, at home or through
  PSN), the network (round trip, its recent max when well above, jitter,
  packet loss over the last second), frames (shown of expected, dropped
  here) and this side's time (decode + wait for the screen). A line out
  of the ordinary turns amber (round trip over 100 ms, loss over 2 %,
  under 90 % of frames shown). "No new picture for N s" is computed on
  every UI frame, so a stream that nearly stops shows at once instead of
  the last good second. Times on this side are only what the Switch
  adds: delay piling up in the network shows in the round trip.
- **Playing away from home goes through PSN, chosen on its own:** a
  paired console that doesn't answer the search here is listed as
  "Away, through PSN" (after 2 s, so the consoles at home answer first)
  and is played over the internet; one that answers is played locally.
  No route setting to get wrong. Connecting through PSN takes 30-45 s
  (most of it waiting for the console through PSN), so each step is shown.
  Leaving a stream that is still connecting doesn't wait for it: it ends
  on a thread of its own.
- **Away from home has its own resolution and bitrate** (720p, 5 Mbps by
  default; frame rate and codec are shared). The console uploads through
  the home connection and doesn't adapt its bitrate: 1080p at 15 Mbps
  over mobile data piled up ~3 s of delay within seconds.
- **Consoles can be added by IPv4 address**, for one a broadcast doesn't
  reach (another subnet, say). Saved in the `chiharu/addresses` record and
  probed one by one by the core's search. Only the address: the console
  tells its name when it answers. Addresses nothing answers at are listed
  as "No answer"; X removes an address.
- **The list shows PS4 or PS5 and the round trip to each console
  nearby**, refreshed every 5 s, not while streaming. A search reply
  tells only PS4 or PS5, so a Pro can't be told apart. The round trip is
  a TCP connection to the Remote Play port, answered by the console's
  network stack (open or, in rest mode, refused): ~4 ms at home. Timing a
  search reply instead gave 100-200 ms, the console's search service
  being slow to answer. Consoles away have no address to time.
- **Y refreshes the console list** by restarting the search. Rows stay:
  borealis doesn't move the focus off a removed view.
- **The search is a service of the engine**: it runs from start to exit
  on threads of its own, and the shell only subscribes to it
  (`watchNetwork`) and asks for a refresh. The UI thread never waits for
  the search: stopping it meant joining a round trip that can take a
  second or more (more through a tunnel away), and the UI froze on tab
  changes and refreshes.
- **Settings are real and few:** resolution (360p-1080p), frame rate,
  bitrate (Auto picks 2/6/10/15 Mbps by resolution), codec (H.264/H.265)
  and swapping A/B and X/Y. Saved at once in the `chiharu/settings`
  record; they apply to the next stream. Settings appear only once they
  work: no placeholders.
- **Languages: English, Spanish, German, French and Italian.** Strings live in `i18n/<locale>/chiharu.json` (borealis' i18n,
  read through `tr()` in the shell), plus `hints.json` for borealis' own
  button hints. English is the fallback. The Switch reports Latin
  American Spanish as `es-419` and Spain's as `es`, Canadian French as
  `fr-CA` and France's as `fr`: one of each, copied to both when the
  romfs is assembled. German, the longest, fits everywhere (checked on
  the Switch). The German, French and Italian strings, the console's
  menu names in them included, are unreviewed by a native speaker. A new language is a folder with those
  two files, and the same keys as English.
- **The console list shows paired consoles at once** as "Looking for
  it..." and A on them waits until the search has placed them (home or
  away): that decides the route. A's hint says what it does (Play, Pair,
  Details).
- **Settings explain playing away** (what to turn on on the console,
  what to expect) and **show the version and licences**. FFmpeg comes
  built GPLv3-or-later (native-deps' configure), which the AGPLv3 allows.
- **Release is the default build type** (none would mean no
  optimisation); Debug is asked for explicitly and logs to nxlink. The
  `.nro` carries a plain icon (千春 on dark grey, `assets/icon.jpg`) and
  `edarbieto` as author. Long texts (help, licences) use their own
  dialog: borealis' text dialog overflowed with them.
- **Hosted at github.com/edarbieto/chiharu, public** (the AGPLv3 asks for
  the source of what is distributed).
- **No UI sounds.** The borealis fork turned them off ("temporarily",
  2023) after crashes, and they would share audren with the stream;
  turning them on means patching borealis. Decided to leave them off.
- **Tailscale is our own code** (`modules/tailscale`), written from the
  protocol: libts3ds and MicroLink were read as references only. It speaks
  ts2021 to the control server (Noise IK over HTTP/1.1 upgrade on port 80,
  then HTTP/2 with nghttp2), capability version 115, and WireGuard to peers,
  through DERP relays until a direct path exists. Sign-in is a QR of the
  login URL, as for PSN. Keys persist in the `chiharu/tailscale` record;
  the node is "chiharu", OS "other", OSVersion "Nintendo Switch". Use
  case: a tailnet node advertising the console's address as a subnet
  route (a /32 is fine).
- **Routing to the tunnel is per destination**: the engine's
  `TunnelNetwork` (a `NetworkProvider`) sends a socket through the tunnel
  when its destination is on a tunnel route and not on a network this
  Switch is on, and through the system's sockets otherwise; at home the
  console is always reached directly. TCP/IP inside the tunnel is lwIP
  (`library/lwip`, a submodule at STABLE-2_2_1, NO_SYS, one lock). /32
  routes are searched for as consoles added by address. Debug builds take
  `nxlink chiharu.nro -- --force-tunnel` to use the tunnel even at home.
- **A WireGuard-only module is deferred**: no public endpoint reaches the
  console at home; Tailscale covers the case.
- **Layers, dependencies only point down:**

  ```
  shell/    GUI. Only talks to engine. Replaceable.
  engine/   stream, video decode/present, audio, input, consoles, settings.
            No UI: reports state through events/callbacks, never calls the
            shell. Returns states/codes; on-screen text lives in shell.
  modules/  wireguard/, tailscale/. Each one a library behind a CMake option,
            implementing a small tunnel interface that engine plugs into the
            core's NetworkProvider. The app works with any of them turned off.
  libchiaki-core   upstream submodule.
  ```

  A module never includes engine or shell; engine never includes shell.
- **UI goal: best possible UX** with controller and touch, in the spirit of
  the original Chiaki `.nro`: console list, flat settings, the system
  keyboard (swkbd) for text input. Advanced options (button mapping, etc.)
  can live in a config file instead of screens.
- **UI toolkit: borealis (xfangfang's fork), pending a prototype.** Reasons:
  Switch look and feel, focus navigation, touch, swkbd, animations and i18n
  out of the box; proven with video streaming in Moonlight-Switch. Risk: it
  is a heavy dependency. The shell
  layer keeps it replaceable. Fallback to evaluate: Plutonium. Ruled out:
  Dear ImGui (poor controller/touch UX), a custom deko3d UI (too much work).

## What the core already gives us

chiaki-ng-core (C++ API under `libchiaking/`) already builds for Switch: libnx crypto provider (`LIBCHIAKING_CRYPTO_LIBNX`),
Switch threading, curl HTTP/WebSocket. Platform services are injected through
`PlatformFactory` (threading, clock, random, network, crypto, http,
websocket, gateway, secure datagram, diagnostics). Network modules hook in
through `NetworkProvider`.

## What we write

- Hardware video decode (ffmpeg with the `nvtegra` hwaccel, an external
  dependency) and presentation.
- Audio output, input mapping (incl. gyro), Switch providers the core lacks.
- Shell (UI) and settings storage.
- Network modules: WireGuard via wg-nx (external library, used as a
  dependency); Tailscale (our own code).

## Build

Needs devkitPro (`switch-dev`, `deko3d`, `uam`, `switch-glm`) and
`DEVKITPRO` set.

```
git submodule update --init    # not --recursive: glfw/SDL are desktop-only
scripts/fetch-deps.sh          # core dependencies into deps/nx
cmake -B build
cmake --build build      # -> build/chiharu.nro
```

borealis renders with deko3d by default; `-DUSE_DEKO3D=OFF` switches to
OpenGL (needs `switch-mesa`, `switch-glfw`). The romfs is
assembled in the build tree from the borealis assets the library loads.

Gotcha: borealis' toolchain file overwrites `CMAKE_<LANG>_FLAGS`, dropping
devkitPro's platform flags (`-march`, `-mtp=soft`, `-D__SWITCH__`). The root
`CMakeLists.txt` puts them back after `project()`; keep that.

## Engine

`engine/engine.hpp` is all the shell sees: plain types, no core headers.
It opens the core (stock curl services + libnx crypto), loads saved users
and consoles, searches the local network on its own thread, and runs one
task at a time (QR sign-in or PIN pairing) on another. The shell's
`TaskDialog` owns that task: closing the dialog cancels it.

First hardware run (2026-12-10): finds a PS5 on the LAN; switching tabs
stops and restarts the search with no hang; heap stays at ~28-29 MiB.
QR sign-in and PIN pairing with a PS5 work; account and pairing survive a
restart. Heap ~30-31 MiB after both.

Decode only, no presentation yet (2026-12-10, PS5, 720p60 10 Mbps H.264):
steady 60 fps, ~1.8 ms per frame in nvtegra. Two "no frame"
errors before the first keyframe, none after. Heap ~53 MiB while
streaming, back to ~30 MiB after leaving.

Presentation works (same day): the picture is drawn with deko3d straight
from the decoder's surfaces, inside borealis' frame, before the UI. Clean
picture, right colours, 60 fps decode kept. This answers the prototype's
open question: borealis' deko3d renderer and our video share one device,
queue and frame.

Controller input (same day): read every 2 ms on its own thread, sent only
on change. All buttons and sticks respond with no noticeable lag; the
stream menu, PS short/held and rest mode work.

Audio (same day): PS5 sends stereo 48 kHz in 10 ms Opus packets. Clean
and in sync to the ear; per 5 s, ~500 packets played, 1-8 dropped and
2-8 times run dry.

Settings (same day): 360p30, 720p60 and 1080p60 H.265 at 30 Mbps all
come as asked; 1080p H.265 decodes in ~3.1 ms a frame at a steady 60
fps. Settings survive a restart; the A/B swap works.

Motion and touch (same day): accelerometer and gyro reach the PS5 (its
on-screen keyboard's motion mode works); the virtual touchpad moves and
clicks in the keyboard's touch mode.

Vibration (same day): in time with Astro's Playroom, nothing left
buzzing; Y refresh works. The lowered levels (low 25 %) feel right: it
blends into the game instead of standing out.

Latency (same day, 720p60 over Wi-Fi): round trip 1-7 ms; arrival to
decoded ~2.4 ms (the decoder queue adds nothing); decoded to drawn ~8 ms
on average, the wait for the UI's refresh, which runs at a steady 60 fps.
Total on this side 6-14 ms, plus up to a refresh until the screen shows
it. That wait can't go without tearing; what showed was skipped frames,
hence frame pacing. 1080p60 at 15 Mbps holds 58-60 fps shown with
pacing: H.264 decodes in ~4.7 ms, H.265 in ~3.6 ms. Wi-Fi spikes (a
159 ms round trip seen) still cut audio and drop frames; no short queue
covers those.

Internet (same day, PS5 at home, Switch on a phone's mobile data,
720p at 5 Mbps): connected in 32 s; round trip 40-60 ms and steady; 54-60
fps shown, with brief drops (4-16 fps) where the mobile network lost
packets; ~20 ms inside the Switch as at home. At 1080p and 15 Mbps it was
smooth for 5 s, then ~3 s behind. Through PSN from home, the stream runs
as locally (round trip 2-5 ms).

Tailscale through a DERP relay (same day, forced at home, 720p60): the
stream starts and runs at 50-59 fps, round trip ~145 ms (the relay is in
another city), audio drops often and one 1 s loss burst. Usable for menus,
not for play: a direct path is needed.

Tailscale with a direct path (same day): at home (forced) it runs as
locally, round trip 2-3 ms over the LAN. Away, on a phone's mobile data,
the console is found through the tunnel in seconds and played with no
PSN step; disco gets through the mobile NAT to the home's public address;
720p at 5 Mbps, round trip 46-73 ms (as through PSN), 53-60 fps, one
~15 s cut where the mobile network dropped both the direct path and the
relay.

Gotcha: an `.nro` runs inside hbmenu's process, so services it leaves
open stay open after it quits. curl's libnx TLS backend opens csrng (and
ssl) in `curl_global_init`, which the core runs once, and closes them
only in `curl_global_cleanup`, which nothing ran: each run leaked a
csrng session until csrng refused (0x615), and streams failed at
`ctrl_startup` with nothing sent. The engine runs the cleanup last when
it closes. Checked: 6 sessions free before each of three runs with a
stream in between. Older leaks only go by restarting hbmenu.

Debug builds show the core's own log (svcOutputDebugString, wrapped at
link time). Started from hbmenu without nxlink (a test away from home),
a Debug build writes its log to `sdmc:/switch/chiharu/log.txt` instead,
and the next run through nxlink prints it first. The standard streams'
devices are replaced for that: freopen on both fails for the second, as
the Switch's file system lets only one handle write a file. Debug builds
also log the stream stats every 5 s with the overlay off.

Gotcha: audren takes one of `num_voices` per voice channel; a stereo
voice with `num_voices = 1` queues buffers that never play, with no
error anywhere. Audio packets also carry an empty format: the real one
comes in the stream's description.

Gotcha: nvdec surfaces are block linear with blocks 2 GOBs (16 rows) high
for both planes, whatever the size; deko3d picks taller blocks by
default, which shows as a picture in squares. The presenter sets the tile
size explicitly. (Luma is padded to a multiple of 32 rows: that is an
alignment, not the block height.)

## Pending

- Tailscale: a README section (setup with a subnet router).
- Have a native speaker review the German, French and Italian strings.

## Testing on the Switch

Over the LAN with nxlink: on the Switch open hbmenu and press Y
(netloader), then on the PC:

```
cmake -B build -DCMAKE_BUILD_TYPE=Debug   # Debug: stdout goes to nxlink
cmake --build build --target run          # build, send, launch, show logs
```

`-DNXLINK_ADDR=<switch ip>` if the broadcast lookup fails. The PC must
accept incoming TCP 28771 for the log stream. Launch hbmenu through a game
(title mode, hold R) rather than the album: applet mode has less memory, so
memory measurements only count in title mode. USB isn't used: nxlink is
network-only, and copying over MTP is slower.

## Next step: borealis prototype

No streaming yet. Build on the Switch:

1. Console list (fake entries are fine), with state and actions.
2. A flat settings screen (resolution, fps, bitrate, toggles).
3. Text input through the system keyboard.

Measure and record here:

- Feel with controller and with touch.
- Startup time, `.nro` size, memory use.
- Whether its renderer can coexist with our own video presentation
  (deko3d vs OpenGL backend).

If borealis doesn't convince, repeat the same prototype with Plutonium.

First run (2026-12-10, OpenGL backend, Debug):

- Screens 1-3 done in `shell/` (fake data). No crashes; delete, swkbd
  text and numeric input work. First impression with controller and touch:
  good.
- Startup: ~0.3 s from borealis init to the first frame (log timestamps).
- `.nro` size: 8.0 MB.
- Memory (title mode, `mallinfo`): ~141-144 MiB of heap in use with the
  OpenGL backend (likely mostly Mesa; deko3d will tell). The kernel's "used memory" is useless:
  libnx maps the whole heap (~3.1 GiB in title mode) at startup.
- swkbd blocks the main loop while open: nothing in a stream may depend on
  the UI thread.
- deko3d backend, same test: ~28-29 MiB of heap, ~0.12 s to the first
  frame, `.nro` 2.5 MB. OpenGL (Mesa) costs ~113 MiB, ~0.16 s and 5.5 MB
  more for the same UI.
- Renderer coexistence with video: works with deko3d (see Engine).
- System locale `es-419` has no borealis strings (falls back to English):
  our own i18n will cover it.
