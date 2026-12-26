# Security Policy

## Threat Model & Hardening Recommendations

`aa2cp-u2ac` runs as a local bridge daemon on an embedded Linux CarPlay dongle (CarlinKit 5.0 / `U2AC35800`) that exposes a local Wi-Fi AP and Bluetooth HFP/RFCOMM interface to your phone.

1. **Change the Default Wi-Fi Passphrase:**
   Stock CarlinKit firmware ships with a well-known default WPA2 passphrase (`12345678`) in `/etc/hostapd.conf`. We strongly recommend changing `wpa_passphrase=` in `/etc/hostapd.conf` to a unique password. `aa2cp-u2ac` automatically reads `/etc/hostapd.conf` at startup and hands the configured passphrase to your phone over encrypted Bluetooth RFCOMM.
2. **Android Auto TLS Authentication Model:**
   Per the Android Auto Protocol specification, the **phone** verifies the **head unit's** X.509 certificate (`/root/aa_hu.pem`), while the phone presents an ephemeral/self-signed certificate. `aap_tls.c` therefore sets `MBEDTLS_SSL_VERIFY_NONE` for the phone's peer certificate while enforcing TLS 1.2 (`TLS-ECDHE-RSA-WITH-AES-128-GCM-SHA256`). Access to TCP `:5277` is protected by your Wi-Fi WPA2 AP passphrase.
3. **Optional Web Dashboard (`web/aa.html` + `scripts/aa2cp.cgi`):**
   The Boa HTTP server on the dongle is unauthenticated by default. The web dashboard is **completely optional** — hands-free Bluetooth HFP auto-connect works without installing it. If you install `aa2cp.cgi`, ensure your Wi-Fi WPA2 passphrase is changed from the default.
4. **Memory & Process Safety:**
   - Android Auto frame reassembly is capped at `2 MiB` per channel (`src/aap_hu.c`) to prevent OOM DoS on 64 MB RAM dongles.
   - `aa2cp-u2ac` uses pure C `/proc` process inspection (`SIGSTOP`) with zero `system()` or shell invocations.
5. **Never Commit Private Keys or Backups:**
   Never commit `/root/aa_hu.pem`, SSH private keys, or SPI flash backups (which contain your paired Bluetooth link keys).

## Reporting a Vulnerability
Please open a GitHub Security Advisory on the `FixedItLabs/aa2cp-u2ac` repository rather than filing a public issue for security-sensitive bugs.
