# Offline Wi-Fi: the Pi as its own hotspot

At home the Pi joins home Wi-Fi as usual. Anywhere else (a gig, no internet), it starts its own
Wi-Fi network, `fxbox`, so the phone can join it and open the web app. Nothing here touches audio.

| | home Wi-Fi | hotspot |
|---|---|---|
| Phone joins | home network | Wi-Fi **fxbox** (WPA2, your password) |
| Web app | `http://fxbox.local:8080` | `http://fxbox.local:8080` or `http://10.42.0.1:8080` |
| SSH from the Mac | `ssh ian@fxbox.local` | join `fxbox` on the Mac first (the Mac then has no internet) |

The phone will say the `fxbox` network has no internet; that's expected. iOS stays joined. If a
page won't load, turn off mobile data for a moment so the phone doesn't try the cellular route.

## How it decides

- **At boot**, `fxbox-net-fallback.service` waits up to 40 s for NetworkManager to join home
  Wi-Fi (20 s more if a handshake is still in progress). If it hasn't, it starts the hotspot.
- **No automatic retry afterwards.** The Pi's Wi-Fi chip is either an access point or a client,
  not both, so looking for home Wi-Fi means switching the hotspot off for ~30 s, which would
  knock the phone off mid-gig. In practice the Pi boots where it's used: at home, home Wi-Fi is
  there at boot; at a gig, it stays a hotspot. If it ever comes up as a hotspot at home (router
  was down), run `sudo fxbox-net home` or reboot.
- **Manual switch**, any time:

```
fxbox-net status          # mode, address, hotspot clients (no sudo needed)
sudo fxbox-net hotspot    # start the hotspot (drops home Wi-Fi and any SSH over it)
sudo fxbox-net home       # rejoin home Wi-Fi; if that fails, it goes back to the hotspot
sudo fxbox-net trial 300  # self-test, below
```

`fxbox-net` is a plain command so the Pisound button can call it later. Logs:
`journalctl -t fxbox-net -u fxbox-net-fallback -u fxbox-net-trial`.

## Install / update

From the Mac, copy just this directory (not the whole repo):

```
ssh ian@fxbox.local mkdir -p fxbox-setup && scp pi/* ian@fxbox.local:fxbox-setup/
ssh -t ian@fxbox.local 'sudo bash ~/fxbox-setup/setup-hotspot.sh'
```

After the sudo password, it asks you to **make up** the hotspot password (8-63 characters,
typed twice; it's what the phone uses to join `fxbox`). It's kept only on the Pi, in the
root-only NetworkManager keyfile `/etc/NetworkManager/system-connections/fxbox-hotspot.nmconnection`.
It is never in the repo. Re-running keeps the password; `--new-password` changes it;
`--uninstall` removes everything. Running the setup doesn't switch networks, so it's safe over SSH.

What it installs:

- **`fxbox-hotspot`** NetworkManager profile: SSID `fxbox`, WPA2-PSK with AES only, 2.4 GHz
  channel 6 (every phone supports it; 5 GHz AP mode on the Pi's chip is pickier), protected
  management frames off (some phones fail to join the Pi's AP with them), shared IPv4 on
  `10.42.0.1/24` (NetworkManager runs DHCP + DNS for clients), no IPv6, not autoconnect
  (the fallback service decides). `fxbox.local` works on the hotspot through avahi (mDNS).
- **`/usr/local/bin/fxbox-net`**, the switch above.
- **`fxbox-net-fallback.service`**, enabled for boot; niced, idle I/O, and boot doesn't wait on it.
- **`/etc/default/fxbox-net`**: `BOOT_WAIT`, `HOME_WAIT`, and `HOME_CONNECTIONS` (which
  profiles count as home; empty = every client Wi-Fi profile). Kept if it already exists.
- **`/usr/local/bin/fxbox-mdns`** and **`fxbox-mdns.service`**, enabled for boot: keeps the
  `fxbox.local` name (next section).

The home Wi-Fi profile (`netplan-wlan0-…`, created by cloud-init) is left alone.

## If `fxbox.local` stops resolving

The name `fxbox.local` is announced by avahi (the Pi's mDNS service). At boot avahi sometimes
decides the name `fxbox` is already taken on the network, logs `Host name conflict, retrying with
fxbox-2`, and announces `fxbox-2.local` instead. The web app is running, but `fxbox.local` points
nowhere. avahi never goes back by itself. This happened on 2026-12-06 after a quick unplug and
replug; the cause isn't pinned down (the conflict came 0.2 s after Wi-Fi's IPv6 address came up).

`fxbox-mdns.service` checks every 20 s and restarts avahi when the announced name isn't the
hostname. The restart doesn't touch audio or the network connection. If the name goes wrong again
straight after a restart, it waits twice as long each time, up to 10 minutes, so a second device
really called `fxbox` can't make it restart avahi in a tight loop.

```
fxbox-mdns status                 # wanted and announced name (no sudo needed)
sudo fxbox-mdns fix               # check once and restart avahi if the name is wrong
journalctl -u fxbox-mdns          # every restart it made
```

Until it has fixed the name (up to ~25 s after the conflict), `http://fxbox-2.local:8080` works.

## Test it

`sudo fxbox-net trial 300` runs the same fallback the boot uses, as its own systemd unit so it
survives the SSH connection dropping: it disconnects home Wi-Fi, waits `BOOT_WAIT` seconds, starts
the hotspot, holds it for 300 s (logging the client count every 15 s), then rejoins home. During
the hold, join `fxbox` on the phone and open the web app. Afterwards:

```
journalctl -u fxbox-net-trial
```

If anything goes wrong and the Pi stays a hotspot, join `fxbox` from the Mac and
`ssh ian@10.42.0.1`, or power-cycle it with home Wi-Fi in range.

The web app has to be running for the phone test. It starts at boot as `fxbox-web.service`; see
"Auto-start on the Pi" in the main README (`systemctl status 'fxbox-*'` shows it).

## Also in this directory: the boot services

`fxbox-jackd.service`, `fxbox-engine.service`, `fxbox-web.service`, `fxbox-jackd.default` and
`install-services.sh` start the audio server, the engine and the web app at boot. They are
separate from the hotspot setup above and documented in the main README under
"Auto-start on the Pi".
