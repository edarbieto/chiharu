# Chiharu

PlayStation Remote Play for the Nintendo Switch, as homebrew (`.nro`).
Built on the [chiaki-ng](https://github.com/streetpea/chiaki-ng) core, with
one aim above the rest: the lowest possible latency and the smoothest
possible picture.

The name is 千春, "a thousand springs", a counterpart to Chiaki (千秋, "a
thousand autumns").

## Features

- PS5 and PS4, at home and away from home (through PSN or Tailscale).
- Up to 1080p at 60 fps, H.264 or H.265, decoded in hardware.
- Stereo sound.
- Motion controls, a touchpad on the touch screen, and rumble and haptics
  on the HD rumble, in three strengths.
- Sign in to PSN by scanning a QR code with a phone: no typing.
- Consoles found on the network by themselves, or added by address.
- Optional stream statistics: network, frames, and where the time goes.
- English, Spanish, German, French and Italian.

## Install

1. Have a Switch that runs homebrew (Atmosphère and hbmenu).
2. Copy `chiharu.nro` to `/switch/` on the SD card.
3. Open it from hbmenu. Launch hbmenu through a game (hold R while
   starting one) rather than the Album: the Album gives homebrew less
   memory.

## First use

1. **Sign in:** Settings > Account > PSN account. Scan the QR code with a
   phone and approve.
2. **Pair:** on the PS5, open Settings > System > Remote Play > Pair
   Device. In Chiharu, pick the console under Consoles and type the PIN it
   shows. (PS4: Settings > Remote Play Connection Settings > Add Device.)
3. **Play:** pick the console. It is woken from rest mode if needed.

## While playing

- **L + R + L3 + R3** opens the stream menu: the PS button (short, for the
  control center, or held, for the home screen), stream statistics,
  disconnect, and rest mode. The Switch has no button to spare for PS:
  Home can't reach an app.
- **Touch screen** (handheld): the top-centre area is the touchpad; the
  bar under it clicks it. Both show for a moment after each touch.
- Buttons are mapped by position, as on a DualSense: B is cross, A is
  circle. Settings can swap A/B and X/Y.

## Away from home

A paired console that isn't on your network is played through PSN. On the
console, turn on:

- Settings > System > Remote Play > Enable Remote Play.
- Settings > System > Power Saving > Features Available in Rest Mode:
  Stay Connected to the Internet, and Enable Turning On PS5 from Network.

Connecting takes 30 to 45 seconds. The console sends through your home's
upload, so away from home has its own resolution and bitrate (720p and 5
Mbps by default). If the picture falls behind, lower them.

## Through Tailscale

If you use [Tailscale](https://tailscale.com), a device at home on your
tailnet can let the Switch reach the console as if it were at home: it
connects in seconds instead of going through PSN.

1. On a device at home that stays on (a server, a Raspberry Pi), share
   the console's address with your tailnet as a subnet route, then
   approve the route in the admin console:

   ```
   sudo tailscale set --advertise-routes=192.168.1.50/32
   ```

   Linux also needs IP forwarding turned on; see Tailscale's subnet
   router guide. A whole network (`192.168.1.0/24`) works too, but then
   add the console in Chiharu by its address: only single addresses are
   searched for through the tunnel.
2. In Chiharu: Settings > Away from home > Tailscale. Scan the QR code
   with your phone and approve the Switch.

Away from home, the console then shows up in the list as if nearby, and
plays with the away-from-home resolution and bitrate. At home, the
console is reached directly, never through the tunnel.

Chiharu looks for a direct path to the device at home; when the networks
in between allow none, packets go through a Tailscale relay, which adds
delay (over 100 ms when the relay is far away). Chiharu carries IPv4
only.

## Tips

- Use 5 GHz Wi-Fi: Bluetooth controllers and 2.4 GHz Wi-Fi share the
  Switch's radio.
- Frame pacing (on by default) shows every frame, one per screen refresh:
  smoother, at up to one refresh more delay. Turn it off for the least
  delay.

## Build

Needs [devkitPro](https://devkitpro.org/) with `switch-dev`, `deko3d`,
`uam` and `switch-glm`, and `DEVKITPRO` set.

```
git clone https://github.com/edarbieto/chiharu
cd chiharu
git submodule update --init    # not --recursive: glfw and SDL are desktop-only
scripts/fetch-deps.sh          # the core's Switch dependencies into deps/nx
cmake -B build
cmake --build build            # -> build/chiharu.nro
```

`cmake -B build -DCMAKE_BUILD_TYPE=Debug` makes a build that logs to
`nxlink`; `cmake --build build --target run` sends it to hbmenu's
netloader (press Y on the Switch).

## Licence

Chiharu is free software under the GNU Affero General Public License,
version 3 (see `LICENSE`), as is the chiaki-ng core it is built on. The
licences of the other libraries are listed in Settings > About.

PlayStation is a trademark of Sony Interactive Entertainment. Chiharu is
not affiliated with or endorsed by Sony.
