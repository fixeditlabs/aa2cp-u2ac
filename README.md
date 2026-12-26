# aa2cp-u2ac — Wireless Android Auto over Wired Apple CarPlay (CarlinKit 5.0 / BYD Atto 3 Fix)

> **FixedItLabs** · Turn a **CarlinKit 5.0 (`CPC200-2air` / `U2AC35800`)** into a **100% hands-free Wireless Android Auto → Wired Apple CarPlay bridge**.
>
> Built and road-tested on a **Hong Kong RHD BYD Atto 3** (DiLink 3.0, firmware `13.1.32.2602033.1`, where USB APK sideloading is locked and native Android Auto is disabled), and designed to work on **any vehicle that supports Wired Apple CarPlay** with **any Android phone** (tested on Samsung Galaxy S26 Ultra / Android 16).

---

## Who Is This For?

If you are dealing with any of these issues, this project was built for you:
- **BYD Atto 3 / Dolphin / Seal / Yuan Plus owners in Hong Kong (and other regions)** where DiLink 3.0 ships with **Wired Apple CarPlay** working, **Android Auto missing or broken**, and **third-party USB APK sideloading (`Third Party Apps 61`) blocked** on newer firmware.
- **CarlinKit 5.0 (`CPC200-2air` / `U2AC35800`) owners** who were told the 5.0 can only pass CarPlay-to-CarPlay and Android Auto-to-Android Auto (and cannot convert Android Auto → CarPlay like a CarlinKit 4.0).
- **Drivers of any CarPlay-only car** (Toyota, Mazda, BMW, Hyundai/Kia, BYD, etc.) who want to run **Wireless Android Auto** (Google Maps, Spotify/YouTube Music, Gemini / Google Assistant, steering-wheel controls) without buying new hardware or modifying the car's infotainment firmware.

---

## What Physical Hardware Is Required (and Why a Phone App Alone Cannot Do This)

A common question is: *"Why can't an Android app just pretend to be an iPhone over Bluetooth or USB?"*

Wired Apple CarPlay enforces **three hardware-level requirements** that an unrooted Android phone cannot satisfy on its own. **The hardware assembly does not have to be a CarlinKit 5.0** — any embedded Linux board or CarPlay dongle that combines these three base physical components can run this architecture. We used a **CarlinKit 5.0 (`U2AC35800`)** simply because it is an inexpensive, off-the-shelf package that already integrates all three on one PCB:

| Base Physical Component | Role in CarPlay Spoofing | CarlinKit 5.0 Implementation | Why an Android Phone Alone Fails |
|---|---|---|---|
| **1. Linux SoC with USB-OTG Gadget Support (ARM / MIPS / RISC-V)** | Presents Apple's USB Vendor/Product IDs, executes USB Role-Switch (HNP), and brings up a **USB-NCM Ethernet interface (`usb0`)** with IPv6 link-local addressing (`fe80::ff:fe00:1`). | `NXP i.MX6UL` (ARM Cortex-A7, 64 MB RAM) running `g_iphone.ko` | Android phones cannot spoof Apple USB descriptors or run a custom USB-NCM CarPlay gadget without a custom kernel. |
| **2. Apple MFi Authentication Coprocessor (I²C hardware chip)** | Signs the **iAP2 hardware challenge-response** over USB when plugged into the car. Without a valid MFi signature, the car refuses to start Wired CarPlay or open TCP port `7000`. | Onboard I²C MFi chip driven by stock `fakeiOSDevice` | Android devices lack an Apple MFi coprocessor; software-only emulators cannot pass hardware iAP2 authentication. |
| **3. Dual-Radio Wireless Chipset (Bluetooth Classic + 5 GHz Wi-Fi AP)** | Simultaneously runs **Bluetooth Classic HFP** (to wake Wireless AA hands-free), **Bluetooth AAP RFCOMM** (`/dev/rfcomm0` for Wi-Fi handoff), and a **5 GHz WPA2 Wi-Fi AP** (`hostapd`) for the Android Auto TLS video/audio tunnel while talking Wired CarPlay over `usb0`. | Broadcom BT/Wi-Fi combo running `hcid` + `hfpd` + `bluetoothDaemon` + `hostapd` | Requires a dedicated bridge node sitting between the phone's Wireless AA stack and the car's Wired USB-NCM link. |

### Porting to Custom Hardware (SBCs & Other CarPlay Dongles)
If you have hardware-hacking experience and want to build your own bridge on another Linux SBC (such as a **Raspberry Pi Zero 2 W / CM4**, **Orange Pi**, or another rooted CarPlay dongle), you only need:
1. **USB-OTG + I²C MFi chip** bringing up the car's USB-NCM network link and completing USB iAP2 authentication so the car's AirPlay/CarPlay TCP port (`:7000`) is reachable.
2. **Bluetooth Classic (HFP + AAP RFCOMM)** + **5 GHz `hostapd` Wi-Fi AP** (with DHCP) for the phone side.
3. Recompile `aa2cp-u2ac` for your target architecture via Zig (`-target aarch64-linux-musl`, `arm-linux-musleabi`, etc.) and pass your board's network/Wi-Fi parameters via `--car-host`, `--ssid`, `--psk`, and `--bssid`.

### Reference Bill of Materials (Tested Setup)
- **Dongle:** CarlinKit 5.0 (`CPC200-2air`, hardware revision `U2AC35800`) with root SSH (`dropbear`) enabled.
- **Vehicle:** Any car with **Wired Apple CarPlay** over USB-A/USB-C data port (verified on Hong Kong RHD BYD Atto 3 DiLink 3.0).
- **Phone:** Any Android phone supporting **Wireless Android Auto** (verified on Samsung Galaxy S26 Ultra, Android 16 / One UI 8).
- **Host PC (for building):** Windows, Linux, or macOS with [Zig 0.13.0](https://ziglang.org/download/) and `git`.

---

## Technical Breakdown: How `aa2cp-u2ac` Works

`aa2cp-u2ac` is a single ~1.45 MB statically linked ARMv7 C binary (`arm-linux-musleabi`) that replaces the dongle's stock forwarding logic (`ARMadb-driver`) while reusing the dongle's proven low-level drivers (`g_iphone.ko`, `fakeiOSDevice`, `bluetoothDaemon`, `hfpd`, `hostapd`).

```text
┌─────────────────────────────────────────────────────────────────────────────┐
│  Android Phone (Wireless Android Auto — Zero App Install Required)          │
│    1. Bluetooth HFP Connect  <── triggers AA wireless auto-launch           │
│    2. Bluetooth AAP RFCOMM   ──> receives Wi-Fi SSID/PSK/BSSID + TCP :5277  │
│    3. 5 GHz Wi-Fi TCP :5277  <── TLS 1.2 (H.264, PCM audio, mic, touch)     │
└───────────────────────────────┬─────────────────────────────────────────────┘
                                │
                                ▼
┌─────────────────────────────────────────────────────────────────────────────┐
│  CarlinKit 5.0 (i.MX6UL Linux · aa2cp-u2ac)                                 │
│    • bt_hfp_dbus.c  — D-Bus client -> hfpd (universal auto-connect)         │
│    • bt_rfcomm.c    — /dev/rfcomm0 Wireless AA Wi-Fi handoff                │
│    • aap_hu.c/tls.c — Android Auto Head Unit (mbedTLS 2.28.9 + protobuf)    │
│    • main_aa2cp.c   — Zero-copy H.264 IDR gate, 44.1 kHz monotonic mixer,   │
│                       24 kHz AAC-ELD mic decoder -> 16 kHz PCM              │
│    • hid_touch.c    — UUID-isolated USB HID touch & steering-wheel parser   │
│    • carplay/       — Wired CarPlay AirPlay source (IPv6 link-local + AEAD) │
└───────────────────────────────┬─────────────────────────────────────────────┘
                                │  USB-NCM Ethernet (usb0)
                                │  [fe80::ff:fe00:1%usb0]:7000
                                ▼
┌─────────────────────────────────────────────────────────────────────────────┐
│  Car Infotainment Head Unit (Wired Apple CarPlay Receiver)                  │
│    • Hardware MFi iAP2 authenticated by dongle's coprocessor                │
│    • Receives H.264 video + AAC-LC audio; sends HID touch + AAC-ELD mic     │
└─────────────────────────────────────────────────────────────────────────────┘
```

### Stage 1 — USB Enumeration & Hardware MFi Handoff
1. At boot, the dongle's stock `g_iphone.ko` and `fakeiOSDevice` perform the USB role-switch and hardware MFi iAP2 authentication with the car, bringing up `usb0` (`fe80::ff:fe00:2/64`) and prompting the car's CarPlay receiver to listen on **`[fe80::ff:fe00:1%usb0]:7000`**.
2. `/root/aa2cp_autostart.sh` pauses stock `ARMadb-driver` (`SIGSTOP`) so it cannot hijack `/dev/rfcomm0` or fight over Android Auto.
3. The moment an Android phone connects to `aa2cp-u2ac`, `main_aa2cp.c` pauses `fakeiOSDevice` via pure-C `/proc/<pid>/comm` inspection (`SIGSTOP` — zero shell calls) and takes over `[fe80::ff:fe00:1%usb0]:7000` directly.

### Stage 2 — Universal Hands-Free Bluetooth Auto-Connect (`bt_hfp_dbus.c` + `bt_rfcomm.c`)
- Raw Bluetooth ACL paging (`hcitool cc`) is **not** enough to wake Android Auto — Android's wireless projection service specifically waits for a **Hands-Free Profile (HFP)** Service Level Connection.
- `bt_hfp_dbus.c` implements a zero-dependency **D-Bus 1.0 binary client** over `/var/run/dbus/system_bus_socket`. It reads every paired phone's MAC address from `/etc/riddle.conf` (`LastConnectedDevice` first, then `DevList`) and calls `net.sf.nohands.hfpd` (`HandsFree.AddDevice` → `AudioGateway.Connect`).
- Within ~1.5 seconds of HFP connecting, Android Auto wakes automatically in the background and opens the dongle's AAP RFCOMM channel (`/dev/rfcomm0`).
- `bt_rfcomm.c` completes the Wireless AA protobuf handshake (`WifiStartRequest` → `WifiInfoRequest` → `WifiInfoResponse`), dynamically reading the dongle's live SSID/PSK from `/etc/hostapd.conf` and BSSID from `/sys/class/net/wlan0/address`.

### Stage 3 — Wireless Android Auto Head Unit (`aap_hu.c` + `aap_tls.c`)
- Listens on `0.0.0.0:5277` for the phone's Wi-Fi TCP connection.
- Performs the Android Auto **TLS 1.2** handshake using **mbedTLS 2.28.9** patched with `patches/mbedtls-utctime.patch` (allowing `±HHMM` UTCTime offsets used by Google's head-unit certificate).
- Advertises a configurable `1280×720@30` profile (auto-detecting **RHD vs. LHD** from `/etc/riddle.conf`'s `CarDrivePosition`), plus audio sinks (`CH_MEDIA` 48 kHz stereo, `CH_SPEECH` & `CH_SYSTEM` 16 kHz mono), mic source (`CH_MIC` 16 kHz mono), input (`CH_INPUT`), and sensors (`CH_SENSOR` driving/night mode).

### Stage 4 — Wired CarPlay AirPlay Session & Zero-Copy Video (`carplay/`)
- Built on an extended fork of `hatak30/cp-bridge` (`oss32/carplay`), upgraded with **dual-stack IPv4 + IPv6 link-local (`%usb0`) sockets** (`carplay/cp_net.h`).
- Executes full CarPlay RTSP bring-up over `[fe80::ff:fe00:1%usb0]:7000`: `pair-setup` (SRP-6a) → `pair-verify` (Curve25519 + Ed25519 + ChaCha20-Poly1305) → `auth-setup` → `SETUP` (event, timing, keepalive) → `GET /info` (display & HID descriptors) → `RECORD` → `modesChanged` → Screen `SETUP`.
- **Zero-Copy H.264 + Fresh IDR Gating:** Android Auto's Annex-B H.264 NALUs are repackaged directly into CarPlay `avcC` / length-prefixed frames with zero re-encoding. Right after CarPlay takes the screen, `aap_hu_request_keyframe()` toggles `VIDEO_FOCUS NATIVE → PROJECTED` and drops stale P-frames until a fresh IDR arrives, ensuring crisp frame #1 with no washed-out ghosting.

### Stage 5 — Monotonic Audio Mixer & Car Microphone (Gemini / Google Assistant)
- **Outbound Audio (Phone → Car):** Resamples `CH_MEDIA` (48 kHz stereo) and `CH_SPEECH`/`CH_SYSTEM` (16 kHz mono, e.g., Google Maps unmuted voice guidance) into two 65,536-frame (~1.5 s) 44.1 kHz stereo ring buffers. A dedicated mixer thread paces output on a **monotonic clock (`23,220 µs` per 1024-sample block)** with adaptive drift catch-up, smooth 150 ms music ducking during Maps voice guidance, randomized `streamConnectionID` per CarPlay audio `SETUP`, and AAC-LC encoding into encrypted CarPlay RTP packets.
- **Inbound Car Mic (Car → Phone):** When Android Auto sends `MIC_REQUEST open=1`, `aa2cp-u2ac` tears down the media stream, switches CarPlay `modesChanged` to `speechMode=1`, and opens CarPlay's `speechRecognition` UDP stream (`type=100`, `0x08000000` AAC-ELD 24 kHz mono). Incoming packets are decrypted with `DataStream-Input-Encryption-Key` (with automatic `Output` key fallback), decoded using the exact ISO/IEC 14496-3 24 kHz mono AAC-ELD AudioSpecificConfig (`F8 EC 30 00` for 480 samples/frame, auto-falling back to `F8 EC 20 00` for 512 samples/frame), downsampled 24 kHz → 16 kHz mono PCM, and pushed to Android Auto `CH_MIC`.

### Stage 6 — USB HID Touchscreen & Steering-Wheel Buttons (`hid_touch.c`)
- Parses every HID descriptor advertised by the car in `GET /info` and tracks each device by its **UUID** (e.g., BYD exposes `uuid=0` for `Touch Screen` `0..1920 × 0..906` and `uuid=1` for `Media Button` 4-key steering wheel controls).
- Isolating reports by UUID prevents touchscreen drags from falsely triggering media buttons and maps normalized `(nx, ny)` coordinates cleanly onto Android Auto's `1280×720` full-bleed canvas.

---

## Prerequisites & Safety Warning

> **WARNING:** Modifying dongle firmware carries a risk of bricking your dongle. Always take a **full 16 MB SPI flash backup** (`/dev/mtd*`) before making any changes.

1. A rooted **CarlinKit 5.0 (`CPC200-2air` / `U2AC35800`)** with `dropbear` SSH enabled.
2. Your own Android Auto Head Unit certificate/key PEM placed at `/root/aa_hu.pem` (**not included** in this repository).
3. [Zig 0.13.0](https://ziglang.org/download/) installed on your host machine (`PATH` or `tools/`) for zero-setup static ARMv7 cross-compilation.

---

## Building from Source

Because `carplay/` is **GPL-3.0** and `fdk-aac` uses the **Fraunhofer FDK AAC License** (which is GPL-incompatible for binary redistribution), **FixedItLabs distributes source code only**. The build scripts automatically fetch `mbedTLS 2.28.9` (applying `patches/mbedtls-utctime.patch`) and `fdk-aac 2.0.3` locally for your personal build:

### Windows (PowerShell)
```powershell
.\scripts\build.ps1
```

### Linux / macOS
```bash
./scripts/build.sh
```

Output: `build/aa2cp-u2ac` (~1.45 MB static ARMv7 ELF binary).

---

## Installation on CarlinKit 5.0

1. Copy `build/aa2cp-u2ac` to `/root/aa2cp-u2ac` on the dongle (`chmod +x /root/aa2cp-u2ac`).
2. Copy your head-unit certificate to `/root/aa_hu.pem` and verify:
   ```sh
   /root/aa2cp-u2ac --version
   /root/aa2cp-u2ac --test-tls
   ```
3. Install the boot watchdog:
   ```sh
   chmod +x /root/aa2cp_autostart.sh
   touch /root/.aa2cp_auto
   ```
   Launch `/root/aa2cp_autostart.sh &` from `/script/start_main_service.sh` (before its tail sleep).
4. **Recommended Security Step:** Change the stock `wpa_passphrase=12345678` in `/etc/hostapd.conf` to a unique password (`aa2cp-u2ac` reads it automatically). See [SECURITY.md](SECURITY.md).
5. **First-time pairing:** Pair your Android phone once to the dongle's Bluetooth (`AutoKit_***`). Every subsequent time you start the car, `aa2cp-u2ac` auto-connects HFP and launches Wireless Android Auto hands-free.

---

## CLI Options

```text
--car-host <addr>         Wired CarPlay receiver address (default: fe80::ff:fe00:1%usb0)
--car-port <port>         Wired CarPlay receiver port (default: 7000)
--pem <path>              Android Auto head-unit PEM path (default: /root/aa_hu.pem)
--width <px>              Android Auto video width (default: 1280)
--height <px>             Android Auto video height (default: 720)
--rhd / --lhd             Force Right-Hand or Left-Hand Drive (default: auto from /etc/riddle.conf)
--ssid / --psk / --bssid  Override Wi-Fi AP handoff parameters (default: auto from hostapd.conf)
--test-tls                Verify /root/aa_hu.pem parses and generates a TLS ClientHello
--hfp-connect <MAC>       Test outbound Bluetooth HFP connect via hfpd D-Bus
--no-car                  Desk testing mode (Wireless AA server only, no CarPlay connect)
```

---

## FAQ

- **Does this modify my BYD Atto 3 or void my car's infotainment software?**
  No. Nothing is installed on or flashed to the car. To the car, the dongle behaves as a standard Wired Apple CarPlay device. Unplug the dongle and the car is 100% stock.
- **Why `1280×720` instead of BYD's native `1920×906`?**
  Android Auto only supports discrete video resolutions (`800×480`, `1280×720`, `1920×1080`). Requesting `1920×906` forces Android Auto to render `1920×1080` with `174 px` vertical margins (top/bottom black bars), which skews BYD's touch scaling. `1280×720` with zero margins fills the BYD screen edge-to-edge with pixel-accurate touch hitboxes.
- **Does it work with multiple Android phones?**
  Yes. `bt_hfp_dbus.c` reads all paired devices from `/etc/riddle.conf` (`LastConnectedDevice` + `DevList`) and cycles through them automatically until a phone connects.
- **Does it work outside Hong Kong (UK, Australia, Singapore, US, EU)?**
  Yes. RHD vs. LHD is auto-detected from `/etc/riddle.conf` (or overridden with `--rhd` / `--lhd`), and the Wired CarPlay receiver protocol works across CarPlay-enabled head units worldwide.

---

## License, Credits & Disclaimer

- **License:** GNU General Public License v3.0 (GPL-3.0) — see [LICENSE](LICENSE).
- **Upstream Attribution:** The CarPlay protocol engine in `carplay/` is forked from **[hatak30/cp-bridge](https://github.com/hatak30/cp-bridge)** (`oss32/carplay`, GPL-3.0). See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for full third-party credits and the Fraunhofer FDK AAC non-redistribution notice.
- **Disclaimer:** Independent open-source project by **FixedItLabs**. Not affiliated with or endorsed by BYD, Apple, Google, or CarlinKit. Use at your own risk and always keep your eyes on the road.
