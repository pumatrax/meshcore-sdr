<div align="center">

# 📡 MeshCore SDR

### MeshCore on the LibreSDR, with no LoRa chip: repeater, companion, room server and observer on one radio

**Unmodified [MeshCore](https://github.com/meshcore-dev/MeshCore) firmware · software LoRa modem on the AD9361 · built into [Tezuka](https://github.com/F5OEO/tezuka_fw) with its own dashboard page**

[![MeshCore](https://img.shields.io/badge/MeshCore-repeater%20%C2%B7%20companion%20%C2%B7%20room-2ea44f?style=for-the-badge)](https://github.com/meshcore-dev/MeshCore)
[![Tezuka](https://img.shields.io/badge/Tezuka-v0.3.24-f5b301?style=for-the-badge)](https://github.com/F5OEO/tezuka_fw)
[![Hardware](https://img.shields.io/badge/LibreSDR-Zynq--7020%20%2B%20AD936x-5bb1f5?style=for-the-badge)](https://github.com/hz12opensource/libresdr)
[![License](https://img.shields.io/badge/license-MIT-c68bff?style=for-the-badge)](LICENSE)

<table>
<tr>
<td width="36%"><img src="docs/libresdr.jpg" alt="The LibreSDR running the MeshCore repeater"></td>
<td width="64%"><img src="docs/screenshots/01-overview.png" alt="MeshCore Repeater page in the Tezuka dashboard"></td>
</tr>
<tr>
<td align="center"><sub>The repeater: a LibreSDR (Zynq-7020 + AD9363) with LoRa antennas on RX1/TX1</sub></td>
<td align="center"><sub>Its MeshCore page in the Tezuka dashboard</sub></td>
</tr>
</table>

</div>

---

## ✨ What it is

A LibreSDR (Zynq-7020 + AD9361) running **real MeshCore nodes**. Your phone and other nodes see them just like any other MeshCore hardware: the repeater relays floods, answers admin logins from the MeshCore app, adverts itself and tracks neighbours.

There is no LoRa chip. The AD9361 samples the band, and a **software LoRa modem** (chirps, Gray mapping, interleaving, Hamming FEC, whitening, CRC) runs on the Zynq's ARM cores. **MeshCore's own firmware is compiled unmodified on Linux.** A thin port layer stands in for the Arduino board and the RadioLib chip.

One **modem service** owns the radio and speaks MeshCore's own [KISS modem protocol](https://github.com/meshcore-dev/MeshCore/blob/main/docs/kiss_modem_protocol.md). Up to four **MeshCore apps** run on it at once, each a node of its own with its own identity and name, switched on and configured independently:

| App | MeshCore code | What it does |
|---|---|---|
| 🔁 **Repeater** | `examples/simple_repeater` | Relays the mesh, admin from the MeshCore app |
| 📱 **Companion** | `examples/companion_radio` | Your own chat node: the MeshCore phone/desktop app connects over the network (TCP port 5000), like a WiFi companion |
| 💬 **Room server** | `examples/simple_room_server` | A bulletin board people log in to from the app; its dashboard page shows the posts and can post as the room |
| 🌍 **Observer** | `examples/simple_repeater`, repeat off | Reports every packet heard to the LetsMesh / MeshCore Canada analyzers. Like MeshCore's own observers it is a repeater node that never forwards: it adverts with its name and location, and you manage it like the repeater |

When one app transmits, the others hear the packet as a nearby second radio would, so the apps see each other on the mesh.

It ships as a package for **F5OEO's Tezuka firmware**, so the rest of the SDR keeps working, and each app gets **its own page in the Tezuka dashboard** (menu: **MeshCore**, an overview with every app's switch, the shared radio and the packet log, and below it Repeater, Companion, Room Server and Observer).

| | |
|---|---|
| 📻 **Every MeshCore radio mode** | All bandwidths from 7.8 to 500 kHz, SF5–SF12, CR 4/5–4/8, US/EU presets or custom. LDRO follows the same rule as RadioLib/MeshCore. |
| 🔁 **Real repeater** | Unmodified MeshCore `simple_repeater`: flood and direct routing, ACL and admin/guest logins, neighbours, regions, stats. |
| 🖥️ **Dashboard page** | Status, traffic, neighbours, radio presets, name and location, **every** repeater setting the MeshCore app can edit, passwords, live CLI console. One-click advert, discover, clock sync and restart. Each app shows its full public key and MeshCore's **contact QR code**, to scan in the MeshCore app. |
| 🗺️ **Map & heard nodes** | Every advert the repeater hears (signature-checked) goes into a node list that survives restarts: names, type, hops, SNR/RSSI, and an OpenStreetMap map (drag, wheel and double-click zoom) with neighbour links. As in MeshCore's `BaseChatMesh`, only the first copy of each advert counts, so a relayed duplicate never overwrites the direct one, and zero-hop adverts show as heard directly. Neighbours get their names and are re-discovered automatically after a restart. |
| 📶 **Receiver health** | Automatic gain (AD9361 slow-attack AGC) by default, or a fixed gain, saved across restarts. A live log of the last 40 receptions shows **who each packet is from and to** (names from the adverts heard, and the repeater it came through), CRC failures and **ADC overload** per packet, so you can tell a bad link from a receiver that is too hot. |
| 🎯 **LTE frequency calibration** | Calibrates the AD9361's reference oscillator against LTE base stations (±0.05 ppm, GPS-locked) in about 15 s, from Tezuka's Calibrate page. Works in North America, where GSM-based Kalibrate has nothing to lock to. |
| 🌍 **Internet reporting (observer)** | MQTT uplink in the community observer format (`meshcore/{IATA}/{PUBKEY}/packets`, signed-token login), so it feeds the **LetsMesh** and **MeshCore Canada** analyzers while the repeater keeps repeating. |
| 🔋 **Mains powered** | Reports a fixed "full" battery to the mesh (configurable), so apps don't flag it as dying. |
| 🛡️ **Settings guard** | If another Tezuka page retunes the AD9361, the modem restores its LO, rates, gain and ports within seconds. When the last MeshCore app is turned off, Maia SDR gets its own settings and frame rate back. |
| 💾 **Risk-free install** | Boots from the SD card like stock Tezuka; your flash is untouched. |

## 🖼️ Screenshots

<table>
<tr>
<td colspan="2"><img src="docs/screenshots/08-meshcore-overview.png" alt="MeshCore overview: apps and the shared modem"><br><sub><b>MeshCore overview:</b> every app with its node, status, packets and on/off switch, a main switch and restart for all of MeshCore, and the modem service that shares the radio between them</sub></td>
</tr>
<tr>
<td colspan="2"><img src="docs/screenshots/06-dashboard.png" alt="Map, heard nodes and recent receptions"><br><sub><b>Live view:</b> a map of every node whose advert was heard, heard nodes with hops, last advert and SNR, and every decoded packet with who it is from and to, the repeater it came through, RSSI, SNR and the gain it arrived at</sub></td>
</tr>
<tr>
<td colspan="2"><img src="docs/screenshots/07-room-server.png" alt="Room server with its posts"><br><sub><b>Room server:</b> the posts members left in the room, kept on the LibreSDR across restarts, and a box to post as the room</sub></td>
</tr>
<tr>
<td colspan="2"><img src="docs/screenshots/09-companion.png" alt="Companion"><br><sub><b>Companion:</b> your own chat node; its contact QR, and how to connect the MeshCore app over the network</sub></td>
</tr>
<tr>
<td width="50%"><img src="docs/screenshots/04-radio-node.png" alt="Radio and node settings"><br><sub><b>Radio & node:</b> region presets, every bandwidth and spreading factor, TX power, RX gain, name, location, advert intervals</sub></td>
<td width="50%"><img src="docs/screenshots/02-all-settings.png" alt="All repeater settings"><br><sub><b>All settings:</b> airtime, delays, flood limits, loop detection, path hash size, CAD, interference threshold, privacy</sub></td>
</tr>
<tr>
<td colspan="2"><img src="docs/screenshots/03-observer.png" alt="Observer with internet reporting"><br><sub><b>Observer:</b> up to three MQTT servers with presets for LetsMesh and MeshCore Canada, signed with the observer's own identity</sub></td>
</tr>
<tr>
<td colspan="2"><img src="docs/screenshots/05-lte-calibration.png" alt="LTE frequency calibration"><br><sub><b>LTE calibration</b> (Calibrate → Kalibrate from RF): four towers agreeing to 0.003–0.07 ppm; Apply now, or save for every boot</sub></td>
</tr>
</table>

## 🎯 LTE frequency calibration

The LibreSDR's 40 MHz crystal was **3.1 ppm** off out of the box: about 2.9 kHz at 915 MHz. Tezuka's Kalibrate uses GSM base stations, which are gone in the US. `ltecal` uses LTE instead:

1. Scans the 100 kHz carrier raster of the chosen bands (common carrier centres first) for the **PSS** sync signal, with a coarse frequency grid wide enough for the crystal's tolerance. A cell counts when its PSS repeats 5 ms later.
2. Records about 200 ms of each cell and measures the offset from the **cyclic prefix of every OFDM symbol**, re-acquiring the timing every 5 ms, then refines it with the PSS phase from one half-frame to the next. Whole-subcarrier aliases (a neighbouring carrier that half-correlates) are tested and rejected.
3. Takes the median over the cells and drops outliers. **Apply** writes the corrected `xo_correction` and retunes the LOs (it lasts until reboot); **Save for every boot** stores it in the U-Boot environment.

It also runs from the shell: `ltecal --bands 13,12,14,5,71` (add `--apply` to correct and re-measure, `-v` for details, `--selftest` for a synthetic-signal check). The MeshCore repeater is paused while it runs, and the radio is handed back as it was.

## 🧰 Tezuka fixes included

These come with the patch, and help whether or not you run the repeater:

- **Kalibrate (GSM)** gets a Stop button and time limits; before, a scan where there is no GSM ran forever and held the receiver.
- **Spectrum / Signal Classifier stay smooth** after visiting Radio Astronomy (it set the spectrometer to 1 frame/s and never set it back).
- **Maia SDR page:** Maia's own *Back* link opened a second dashboard inside the frame; it is hidden there now.
- **Radio tools share the AD9361 cleanly:** the repeater, `kal` and `ltecal` save and restore Maia's settings, and never leave it at a rate it cannot run.

## 🧭 How it fits together

```mermaid
flowchart LR
  subgraph AIR[" "]
    N1([📱 MeshCore nodes])
  end
  subgraph LIBRE["LibreSDR · Tezuka firmware"]
    direction LR
    AD[AD9361<br/>RX1 / TX1] <-->|IIO, 1 MSPS| MOD[Modem service<br/>software LoRa<br/>chirp DSP + codec]
    MOD <-->|KISS, TCP 5020| REP[Repeater<br/>simple_repeater]
    MOD <-->|KISS| COMP[Companion<br/>companion_radio]
    MOD <-->|KISS| ROOM[Room server<br/>simple_room_server]
    MOD <-->|KISS| OBS[Observer<br/>simple_repeater, repeat off<br/>+ MQTT uplink]
    REP & ROOM & COMP & OBS & MOD <--> MQ[(Tezuka<br/>mosquitto)]
    MQ <--> UI[Dashboard pages]
  end
  N1 <-. LoRa .-> AD
  PH([📱 MeshCore app]) <-->|TCP 5000| COMP
  OBS -->|WSS 443, Ed25519 token| AN[(LetsMesh / MeshCore<br/>analyzers)]
```

* **`src/dsp`** contains the LoRa PHY: modulator, and a receiver that syncs on the preamble, estimates CFO and timing, decodes the header and payload, and estimates SNR and RSSI. It's verified on air against real MeshCore nodes, and in loopback across the full BW × SF × CR matrix.
* **`src/radio`** is `SDRRadio`, a `mesh::Radio` implementation. It picks the sample rate per bandwidth (exactly 4 samples per chip, decimated by an integer), with an IF offset away from DC. It scores packets the same way MeshCore's `RadioLibWrapper` does, and estimates airtime. `KissRadio` is the `mesh::Radio` the apps use: a host of MeshCore's KISS modem protocol (one packet in flight, TxDone, RxMeta, channel busy), connected to the modem service.
* **`src/modem`** is the modem service: `SDRRadio` behind MeshCore's KISS modem protocol on `127.0.0.1:5020`, for several apps at once. Received packets go to every app; transmissions take turns, and an app sees the channel as busy while another app's packet is waiting or on air.
* **`src/app`** holds the processes around MeshCore's examples: repeater and room server (CLI and dashboard control), companion (the companion protocol over TCP through MeshCore's own Ethernet interface). The observer is the repeater process run with `--observer`.
* **`src/sdr`** handles AD9361 setup over libiio. It uses `libad9361` to load the FIR the chip needs below 2.08 MSPS.
* **`src/port`** contains the Arduino/board shims that let MeshCore's code build and run as a Linux process. MeshCore's `reboot` command restarts the service.
* **`src/control`** has the local CLI (TCP `127.0.0.1:5010`), the MQTT control channel for the dashboard, and the **observer** uplink.
* **`tezuka/`** holds the Buildroot package, the init script (`S62meshcore`: the modem plus the apps that are switched on), the dashboard pages and a small patch for Tezuka (menu entries, on/off switches, MQTT client WebSockets).

## 🚀 Quick start

### Option 1: firmware image (SD card)

1. Download `tezuka-libre-*-meshcore.zip` from the [Releases](../../releases).
2. Format an SD card as **FAT32** and copy everything in **`sdimg/`** to its root.
3. Put the card in the LibreSDR, set it to boot from **SD**, and power it on.
4. Open **http://&lt;libresdr-ip&gt;/** and go to **Application → MeshCore**. Pick your region preset in the Radio card and switch the **Repeater** on.
5. On the Repeater page, **change the admin password** (Access card).
6. Optional: switch on the **Companion** (then connect the MeshCore app by TCP to the LibreSDR's address, port 5000), the **Room Server** or the **Observer** (both ask for a name, admin password and optional location before they first start), from the MeshCore overview or their own pages.

Updating from v0.1.x: the repeater keeps its identity, settings and start-at-boot choice. Internet reporting is now the Observer app, with its own key: set it up and switch it on from its page (it starts from the repeater's earlier reporting settings).

> [!IMPORTANT]
> The default MeshCore admin password is `password`. Tezuka's MQTT/dashboard is unauthenticated on your LAN by design, so keep the device on a network you trust.

### Option 2: build Tezuka yourself

```bash
git clone https://github.com/F5OEO/tezuka_fw && cd tezuka_fw
git checkout v0.3.24
git clone https://github.com/pumatrax/meshcore-sdr ../meshcore-sdr
../meshcore-sdr/tezuka/install.sh .        # package + dashboard page + patch
./getbuildroot.sh
./build.sh libre                           # -> build/libre.zip
```

Needs the usual Buildroot host tools, plus `jq`, Node.js (for the dashboard bundle) and `libclang-dev` (Maia-SDR bindings).

### Option 3: run it on a PC against the LibreSDR

This is handy for development. The repeater talks to the SDR over the network through `iiod`.

```bash
sudo apt install libiio-dev libad9361-dev libmosquitto-dev cmake g++
git clone https://github.com/meshcore-dev/MeshCore third_party/MeshCore
git -C third_party/MeshCore checkout 0ec908371c9e     # version the package is pinned to
git clone https://github.com/rweather/arduinolibs third_party/Crypto-src
git clone https://github.com/densaugeo/base64_arduino third_party/base64/src-1.4.0   # for the companion
cmake -B build && cmake --build build -j
./build/meshcore-sdr-modem -u ip:<libresdr-ip> -d ./modem-data &        # owns the radio
./build/meshcore-sdr-repeater -d ./repeater-data                       # apps connect to 127.0.0.1:5020
./build/meshcore-sdr-companion -d ./companion-data                     # MeshCore app: TCP port 5000
```

Every program takes `--help`. `meshcore-sdr-repeater-direct -u ip:<libresdr-ip>` is the single repeater that drives the radio itself (no modem service).

## 🌍 Internet reporting (observer)

Normal MeshCore hardware has to choose between being a repeater or an observer. Here the **Observer** is an app of its own next to the repeater, with its own identity, name and location, so you can run both at once. As with MeshCore's own observers (a repeater with an uploader) it is MeshCore's `simple_repeater` with repeat off: it never forwards, and it adverts as a repeater (MeshCore has no observer node type), which is how the analyzer maps get its location. Every packet the radio hears is published once:

| Topic | Content |
|---|---|
| `meshcore/{IATA}/{PUBKEY}/packets` | `origin`, `origin_id`, `timestamp`, `direction`, `packet_type`, `route`, `len`, `payload_len`, `raw` hex, `SNR`, `RSSI`, `score`, `duration`, MeshCore packet `hash` |
| `meshcore/{IATA}/{PUBKEY}/status` | online/offline (with last will), radio, firmware, uptime, noise floor, counters (every 5 min) |

Login uses the analyzers' token scheme: username `v1_<PUBKEY>`, and a JWT-style token **signed by the observer's own MeshCore Ed25519 identity**. Presets are included for LetsMesh US and MeshCore Canada, and any MQTT broker works (TCP or WebSockets, TLS optional). The observer waits for NTP before connecting, because tokens and TLS need the right time.

Payload format follows [Cisien/meshcoretomqtt](https://github.com/Cisien/meshcoretomqtt) and [agessaman/meshcore-packet-capture](https://github.com/agessaman/meshcore-packet-capture).

## 🧪 Status

| | |
|---|---|
| ✅ On air, SF7 / 62.5 kHz | Received and relayed real MeshCore traffic; admin login from the app; adverts seen by nodes |
| ✅ Runs on the LibreSDR | About 9% CPU on the Zynq-7020 at 62.5 kHz |
| ✅ Loopback, all modes | Every BW 7.8–500 kHz × SF5–12 × CR 4/5 and 4/8, 0 failures |
| ✅ Observer | Token verified by an independent Ed25519 implementation; MQTT and WebSockets tested |
| 🟡 SF5 / SF6 | Implemented from Semtech's time-on-air framing; **not yet verified against a real radio** |
| ✅ Busy-channel reception | Packets from nodes talking through the repeater decode cleanly while it relays (the RX stream no longer loses samples while a reply is being built); live `rx_gaps` counter |
| ✅ LTE calibration | 4 cells in 12–20 s on bands 12/13/14; cells agree within 0.003 ppm; after Apply the error reads 0.008 ppm |
| ✅ Shared modem | Repeater on the modem service: 20-minute soak on air, 16 transmissions, 0 failures, 0 RX sample gaps; TxDone well inside MeshCore's send timeout (streamed TX, first samples on air after 12 ms) |
| ✅ Room server, observer | Run next to the repeater on the modem, each with its own identity; they hear the repeater's packets as a second radio would. On air: room server logins from the MeshCore app; the observer's advert relayed by the mesh and placed on the LetsMesh map; pings answered by the repeater |
| ✅ Sharing the radio | Tezuka pages that take the AD9361's RX stream (Radio, IQ Tape) no longer leave MeshCore deaf: the modem re-creates its RX buffer within about half a second. MeshCore's main switch frees the radio for them |
| 🟡 Companion | Companion protocol checked over TCP (device info, self info, contacts saved and reloaded); not yet tried with the MeshCore phone app |
| 🟡 RSSI calibration | Approximate; noise floor reads low |
| ℹ️ TX power | About +7 dBm max from the AD9361 (no PA on the LibreSDR) |

> [!NOTE]
> This is an experimental, amateur project. You are responsible for operating within your local ISM-band rules (frequency, power, duty cycle).

## 🙏 Credits

* **[MeshCore](https://github.com/meshcore-dev/MeshCore)** by the MeshCore developers (MIT). The repeater *is* their code.
* **[Tezuka](https://github.com/F5OEO/tezuka_fw)** by **F5OEO / Evariste** (GPL-3.0). The firmware, dashboard and SD-boot setup this builds on. Consider [sponsoring](https://github.com/sponsors/F5OEO).
* **[arduinolibs Crypto](https://github.com/rweather/arduinolibs)** by Rhys Weatherley (MIT), and **[base64_arduino](https://github.com/densaugeo/base64_arduino)** by densaugeo (MIT), as used by MeshCore.
* **Analog Devices** [libiio](https://github.com/analogdevicesinc/libiio) / [libad9361-iio](https://github.com/analogdevicesinc/libad9361-iio).
* **[hz12opensource/libresdr](https://github.com/hz12opensource/libresdr)** for the LibreSDR hardware support.
* The MeshCore community observer tools, for the MQTT format.

## 📄 License

The code in this repository is under the **MIT License** (see [LICENSE](LICENSE)). `tezuka/patches/` modifies files of tezuka_fw and is licensed **GPL-3.0** like Tezuka. MeshCore and the other dependencies are fetched at build time under their own licenses.
