# Third-Party Notices & Attribution

`aa2cp-u2ac` stands on the shoulders of excellent open-source projects. We are deeply grateful to their authors and maintain strict compliance with their licenses.

## 1. `carplay/` — Forked from `hatak30/cp-bridge` (`oss32/carplay`)
- **Upstream:** https://github.com/hatak30/cp-bridge
- **License:** GNU General Public License v3.0 (GPL-3.0) — see `LICENSE` in this repository.
- **Modifications by FixedItLabs (2026):**
  - Added dual-stack IPv4 + IPv6 link-local (`fe80::%usb0`) networking in `carplay/cp_net.h` for USB-NCM Wired CarPlay head units.
  - Added `carplay/cp_aac_fdk.c` implementing AAC-LC encoding and AAC-ELD decoding.
  - Randomized `streamConnectionID` per audio/mic `SETUP` in `carplay/cp_audio.c` and `carplay/cp_session.c` to prevent receiver replay rejection on stream reopen.
  - Added dual-key (`Input`/`Output`) AEAD decryption fallback and packet diagnostics in `mic_loop` (`carplay/cp_session.c`).

## 2. `carplay/third_party/monocypher/`
- **Upstream:** https://monocypher.org (Loup Vaillant)
- **License:** Dual-licensed under CC0 1.0 Universal (Public Domain) and BSD-2-Clause.

## 3. `carplay/third_party/libtommath/`
- **Upstream:** https://github.com/libtom/libtommath
- **License:** The Unlicense (Public Domain) — see `carplay/third_party/libtommath/LICENSE`.

## 4. Mbed TLS 2.28.x (Fetched at build time)
- **Upstream:** https://github.com/Mbed-TLS/mbedtls
- **License:** Apache License 2.0 (GPL-3.0 compatible).
- **Patch:** `patches/mbedtls-utctime.patch` adds support for `±HHMM` UTCTime offsets required by Android Auto head-unit certificates.

## 5. Fraunhofer FDK AAC (Optional, User-Compiled — NOT Redistributed)
- **Upstream:** https://github.com/mstorsjo/fdk-aac
- **License:** Software License for The Fraunhofer FDK AAC Codec Library for Android (non-free / GPL-incompatible).
- **Important Legal Notice:** Because the Fraunhofer FDK AAC license contains terms incompatible with GPL-3.0 §7, **FixedItLabs does not distribute prebuilt binaries statically linked with `fdk-aac`**. Users who compile `aa2cp-u2ac` from source with `fdk-aac` do so locally for personal use only and must not redistribute the resulting combined binary.
