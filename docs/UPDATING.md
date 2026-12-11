# Updating the bridge firmware

The board normally runs with the printer attached and has no USB cable, so the
update path is over Wi-Fi: build, POST the image to the board's own LAN
address, wait for it to reboot. No cable, no power cycle, no setup AP.

The board no longer leaves bridge mode when the printer is missing. It keeps
the management web UI on the LAN, and only raises the setup AP
(`printer-bridge`) when the **uplink** is gone — never because the printer is
off. A board that cannot reach the router keeps retrying and brings the AP up
after about 30 s; it takes the AP down again as soon as the station associates. The
LAN address is the board's own address on the printer's subnet, `<network>.50`
by default; it follows a subnet change automatically (see the README).

## 1. Build

```sh
tools/build.sh
```

ESP-IDF 5.5 lives at `~/esp/esp-idf`; the script pins Python 3.11 because the
system `python3` is 3.15, which IDF 5.5 rejects. See
[TOOLCHAIN.md](TOOLCHAIN.md).

The output is `build/printer_bridge.bin` (~870 KB). Keep a copy of the last
known-good image — see *Recovery* below.

## 2. What the update does and does not touch

| | |
| --- | --- |
| Firmware (app image) | replaced |
| Wi-Fi credentials (NVS) | kept |
| `otadata` / boot slot | switched to the other OTA slot |
| The printer | untouched |
| Router configuration | untouched |

`partitions.csv` defines two OTA slots, so the image that was running stays in
flash as a fallback for one generation. Updating twice overwrites the older
slot; there is no third copy.

The upload is verified (`esp_ota_end()`) before the boot slot is switched, so a
truncated or corrupt upload is rejected and the board keeps running the old
image. There is **no automatic rollback** of an image that boots but
misbehaves (`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE` is off) — see *Recovery*.

## 3. Upload over the LAN

The board answers on its management address, `<network>.50` (here
`192.168.9.50`). The web server uses HTTP Basic auth; the default login is
`admin` / `printbridge`.

```sh
curl -u admin:printbridge --data-binary @build/printer_bridge.bin \
     http://192.168.9.50/ota
```

or open <http://192.168.9.50/ota> in a browser, log in, and pick the file.

A successful upload prints `Update OK, rebooting...` and the board restarts
about 1.5 s later. It rejoins the router by itself and is back at `.50` within
~20–30 s. If `curl` returns nothing and times out, the upload failed and the
board is still running the old image; check that `.50` answers before retrying.

## 4. Verify

```sh
curl -s -u admin:printbridge http://192.168.9.50/diag
ping -c3 192.168.9.100
nc -w3 192.168.9.100 9100 </dev/null && echo print-ok
```

`/diag` returns one line of JSON:

| field | meaning |
| --- | --- |
| `version` | `git describe` of the tree the build system configured from; carries `-dirty` for an uncommitted tree and can lag behind the commit |
| `sha` | first 12 hex of the ELF's SHA-256 — the authoritative build id |
| `idf` | ESP-IDF revision the image was built against |
| `uptime` | seconds since boot |
| `temp_c` | die temperature from the PHY sensor, or `null` |
| `wifi`, `ssid`, `rssi`, `channel` | uplink state |
| `mgmt_ip`, `host` | the board's LAN address and the configured host octet |
| `printer_ip`, `printer_known` | the address learned from the printer's traffic |
| `free_heap` | bytes free on the heap |
| `link` | printer's Ethernet link is up |
| `wifi_rx` | frames received from the access point |
| `wifi_mgmt` | of those, handed to lwIP (our own address) |
| `wifi_bridged` / `wifi_bridge_fail` | of those, sent to the printer / failed |
| `eth_rx`, `eth_fwd`, `eth_fwd_fail` | the same for frames from the printer |
| `wifi_dhcp`, `eth_dhcp` | DHCP frames seen on each side |
| `wifi_len`, `wifi_etype`, `wifi_dst`, `wifi_src` | the last frame from the AP |
| `eth_len`, `eth_etype`, `eth_src` | the last frame from the printer |
| `nic`, `nic_found` | the printer's MAC, once learned |
| `own` | the board's Ethernet MAC |

To confirm the update actually landed, compare `sha` with the image you built:

```sh
sha256sum build/printer_bridge.elf | cut -c1-12
```

A healthy bridge after a minute of use looks like `link:1`, `nic_found:1`,
`wifi_bridged` and `eth_fwd` both climbing, and `*_fail` near zero (a few
`wifi_bridge_fail` at boot are frames sent before the Ethernet link came up).

**`nic_found:0` right after a reboot is normal.** The board does not know the
printer's MAC yet, so it broadcasts frames for the printer instead; the reply
teaches it the address and everything is unicast from then on. The first
packets can therefore be slow (a few hundred ms while ARP settles). If
`nic_found` stays 0 and `eth_rx` stays 0, the printer is not sending anything
back — check the cable and that the printer is awake.

## 5. Fallback: setup mode

Use this if the management address does not answer: wrong web password, an
address collision, or a board whose router is unreachable.

1. Wait ~30 s for the setup AP to appear (the station has to fail its retries
   first). No power cycle and no cable juggling needed: the board stays in
   bridge mode and keeps retrying the router the whole time.
2. Join **`printer-bridge`**, password **`printbridge`**.
3. Open <http://192.168.4.1/ota>, log in (default `admin` / `printbridge`),
   upload the image.
4. The board reboots, rejoins the router and the AP goes away.

The same page at <http://192.168.4.1/> sets new Wi-Fi credentials.

## 6. Fallback: USB serial

Only when the board cannot be reached over Wi-Fi at all, and only with physical
access — the board has one data port, so the UART adapter and the host's USB
Wi-Fi dongle cannot both be attached:

```sh
tools/flash.sh /dev/ttyUSB0     # flash + monitor
tools/flash.sh                  # default port
```

This writes bootloader, partition table and the app over the ROM loader, so it
also recovers a board whose OTA slot will not boot. The serial monitor prints
the `example_sta2wired` log, including the reason a receive callback or the
management address failed to come up.

## 7. Recovery from a bad image

The board keeps the previous image for one generation, but nothing switches
back automatically. In order of preference:

1. **Upload a good image over the LAN** — the usual case, if the management
   address still answers.
2. **Setup mode** (section 5) — if the board boots but never joins.
3. **USB serial** (section 6) — if it does not boot at all.
4. **`esptool.py erase_flash` then `tools/flash.sh`** — last resort. This wipes
   NVS, so the Wi-Fi credentials are lost and the board comes up in setup mode.

## Changing the management address

The last octet is `CONFIG_EXAMPLE_MANAGEMENT_HOST` (default 50) and can be
changed at runtime on the dashboard; it is stored in NVS. The network part is
learned from the printer's DHCP lease, so a subnet change needs no rebuild.
`CONFIG_EXAMPLE_MANAGEMENT_ADDR` is only the fallback used before the printer's
lease is seen. Keep the host octet outside the router's DHCP pool
(`192.168.9.100`–`249` here) and away from the printer's address: the board
answers ARP for it, so a collision steals that host's traffic.

The board does not use DHCP for this address on purpose — it shares the station
MAC with the printer, so a DHCP client here would take the printer's lease.
