# Bridge behaviour

This is the reference for "what happens if…" once the board is provisioned and
in bridge mode. Quick start is [../README.md](../README.md); firmware updates
are [UPDATING.md](UPDATING.md).

```
printer --Ethernet--> WT32-ETH01 --Wi-Fi--> router --LAN--> your host
```

## 1. One device on the LAN, not two

The board rewrites every frame from the printer to use its **own station MAC**,
and rewrites frames for that MAC back to the printer's NIC address on the way
out. The router therefore sees a single client:

- the printer's DHCP lease belongs to the board's MAC, so it survives a printer
  that is switched off, unplugged, or replaced;
- the board and the printer cannot be told apart by the LAN, which is what makes
  the printer reachable at its usual address (`192.168.9.100` here) with no
  configuration on the router.

Consequences: one device per Ethernet port, IPv4 and ARP only (other EtherTypes
are dropped), and the printer must not also be wired to the LAN by another path.

## 2. The board's own address

The board needs an address of its own for the web UI, but it cannot use DHCP —
it shares the station MAC, so a DHCP client would take the printer's lease.
Instead the address is static in shape and dynamic in its network part:

```
<printer's network> . <host octet>      192.168.9.0/24  -> 192.168.9.50
                                        192.168.20.0/24 -> 192.168.20.50
```

| Input | Where it comes from |
| --- | --- |
| network part | learned from the printer's IPv4 traffic: source address for frames arriving on Ethernet, destination address for frames arriving from Wi-Fi |
| netmask, gateway | learned from the printer's DHCP OFFER/ACK |
| host octet | `CONFIG_EXAMPLE_MANAGEMENT_HOST`, default `50`, changeable from the dashboard, stored in NVS (`bridge/mgmt_host`) |

Collision handling: if the computed address equals the printer's or the
gateway's, the last octet is bumped. Before the printer has sent a single frame
the board uses the compile-time fallback `192.168.9.50/24`, so a LAN that has
never been seen needs that address to be reachable — or the setup AP.

This is why a subnet change needs no reflash: move the router to
`192.168.20.0/24`, and as soon as the printer renews or talks, the board follows
it to `192.168.20.50`.

**Caveat:** the network part is learned from the printer, not from the router.
A printer that is off at boot leaves the board on the fallback address until the
printer sends something.

## 3. Uplink first, setup AP second

The setup AP (`printer-bridge` / `printbridge`, `192.168.4.1`) is a fallback for
a missing **uplink**. It is never a reaction to the printer.

| Situation | Uplink | Setup AP |
| --- | --- | --- |
| Normal boot, router reachable | joins, `x.x.x.50` | off |
| Printer off, router reachable | joins, `x.x.x.50` | off — the board waits for the printer |
| Router off / out of range / wrong password | keeps retrying | on about 30 s after power-on |
| Router returns while the AP is up | joins | off within ~5 s |

Timing: `connect_wifi()` spends up to 10 s on the first attempt, then
`ap_policy_task` polls every 5 s and raises the AP after 20 s without an
association. The grace period keeps a normal roam or a brief router reboot from
flapping the AP.

Once the AP is up the station keeps retrying: every
`WIFI_EVENT_STA_DISCONNECTED` calls `esp_wifi_connect()` again, and the mode
change that raises the AP re-arms the station explicitly. A router that comes
back is picked up on its own, with no reboot and no power cycle.

Cases that do **not** recover by waiting:

- **wrong stored password** — the retry loop fails forever. Fix it from
  `http://192.168.4.1/`; submitting credentials reboots the board into bridge
  mode.
- **no credentials at all** — that is provisioning mode, a different path. There
  is no SSID to retry, so it sits on the AP until you enter one.

Tearing the AP down is a Wi-Fi mode change, so the station re-associates: expect
a 1–2 s pause in bridging. The printer keeps its lease.

## 4. Printer power timing

- **Printer on 2 minutes after the board:** the board is already on the router,
  holding the address. When the link comes up, bridging starts and the printer
  gets (or keeps) its lease.
- **Printer off for 5 minutes:** the uplink is unaffected. On link-down the
  board forgets the printer's MAC, so a replacement printer is learned too.
- **Printer silent but linked:** frames for it are broadcast until it answers,
  which is how its MAC is learned after every reboot. `nic_found: 0` with
  `link: 1` means the printer has not sent anything yet, not that the bridge is
  broken.

## 5. Web UI

HTTP Basic auth on every endpoint, including `/ota`. Credentials default to
`admin` / `printbridge` and are stored in NVS (`bridge/web_user`,
`bridge/web_pass`); the password can be changed from the dashboard and must be
8–63 characters. They are stored as plain text in NVS — the protection is the
login, not the flash.

| Endpoint | Method | Purpose |
| --- | --- | --- |
| `/` | GET | dashboard; also handles `?host=`, `?ssid=`, `?password=` |
| `/scan` | GET | Wi-Fi scan, used by the dashboard's network picker |
| `/diag` | GET | counters and state as JSON |
| `/api/status` | GET | same JSON; the dashboard polls it every 2 s |
| `/ota` | GET | upload page |
| `/ota` | POST | raw image body, writes the inactive slot and reboots |
| `/password` | POST | change the web password (`user`, `pass`, `pass2`) |

The same server runs on the setup AP, so `192.168.4.1` serves the dashboard,
`/diag` and `/ota` while the uplink is down.

## 6. Temperature

The plain ESP32 has no `temperature_sensor` driver in IDF 5.5, so the dashboard
reads the PHY-owned sensor through the legacy `temprature_sens_read()` (the
typo is the ABI). It reports the **die** temperature, ±5 °C — useful for "is the
board cooking", not for ambient. Readings outside −40…125 °C are rejected and
`temp_c` is `null`.

### Power, and why the die reads warm

The board is roughly a 0.5 W load: the station in modem sleep (~35 mA at 3.3 V)
plus the LAN8720 PHY (~40 mA), with ~500 mA spikes at boot during RF
calibration.

`CONFIG_EXAMPLE_WIFI_MODEM_SLEEP` is what makes that possible. Measured on this
board, same traffic, only the setting changed:

| | `WIFI_PS_NONE` | `WIFI_PS_MIN_MODEM` |
| --- | --- | --- |
| die temperature | 76.7 °C | 59–61 °C |
| idle RTT from the LAN | ~3 ms | 38–231 ms (avg 136) |
| OTA, 883 KB image | 8.6 s | 8.0 s |
| ARP to the printer | reliable | back-to-back only; 1/10 after idle until M2U (below) |

The latency is the DTIM wait: unicast is buffered by the AP and delivered on
the station's next wake. Bulk transfer is unaffected because the station stays
awake while data is flowing.

Modem sleep needs an AP that holds group-addressed traffic until the DTIM. Three
things matter:

- `CONFIG_ESP_WIFI_SLP_DEFAULT_WAIT_BROADCAST_DATA_TIME=30` — the wcn36xx AP
  delivers its buffered burst over tens of milliseconds. At the default 15 ms
  the printer became **completely** unreachable in testing (the board missed
  every ARP request); at 30 ms it is reliable. This window only matters while
  group frames are still transmitted as group frames; with multicast-to-unicast
  below they arrive as ordinary unicast and it stops mattering.
- The AP-side group-key fix (`msm8916-openwrt`,
  `wcn36xx-keep-ap-group-key-in-software.patch`) is required; without it the
  AP cannot encrypt group frames at all.
- Multicast-to-unicast (below) is required for a station that actually dozes.

### Multicast-to-unicast

mac80211 can clone each ARP/IP/IPv6 group frame once per associated station and
rewrite the destination to that station's own address, so the frame rides the
unicast power-save path the AP already buffers. Everything is AP-side: the
board — and any phone — just receives a normal unicast frame, encrypted with
its own key. There is nothing to enable on the client.

Measured on this board against `msm8916-openwrt` (wcn36xx, mac80211 6.12.112),
station in `WIFI_PS_MIN_MODEM`, AP idle between probes:

| | M2U off | M2U on |
| --- | --- | --- |
| 1 broadcast ARP after 20 s idle, ×10 | 1/10 replies | **10/10** |
| 5 probes spaced 20 s | 0/5 replies, 2/5 frames | **5/5 replies, 5/5 frames** |
| 30 back-to-back probes | — | **30/30** |
| 100 UDP broadcasts at 50 ms | — | **100/100** |

Enable it on the AP and reload:

```sh
uci set wireless.default_radio0.multicast_to_unicast=1
uci commit wireless && wifi reload
```

Two details worth knowing. OpenWrt's `ap.uc` forces `ap_isolate=1` whenever the
option is set; on a bridged AP that only removes mac80211's internal forward
copy (it does not isolate clients), and the AP port's `hairpin_mode` is what
lets the bridge hand the frame back to the wireless side, where the conversion
runs. Without M2U the AP transmits group frames the instant they arrive, a
dozing station misses them, and the printer disappears as soon as a neighbour
entry expires — that was the 1/10 case above.

If the AP cannot be configured (a hotspot or an ISP box), `CONFIG_EXAMPLE_WIFI_MODEM_SLEEP=n`
remains the fallback: no dozing, no missed group frames, ~17 °C hotter.

A die in the 70s with modem sleep on means the enclosure has no airflow — or
that the board is fed 5 V through its linear regulator, which burns another
~0.3 W next to the ESP32. Feeding the 3V3 pin directly from a regulated 3.3 V
supply (1 A is ample) removes that.

### Squeezing the last degrees

Once the station dozes, the firmware has very little left to give. Measured on
this board, 18 samples at 20 s each per row, same traffic, same room:

| Build | mean die |
| --- | --- |
| 160 MHz, beacon/TBTT code in flash | 60.0 °C |
| 80 MHz + `CONFIG_ESP_WIFI_SLP_IRAM_OPT` | 59.2 °C |
| + `CONFIG_ESP_WIFI_SLP_DEFAULT_MIN_ACTIVE_TIME=20` | 59.4 °C — no change, reverted |

Halving the clock buys about a degree, so the shipped build stays at 160 MHz:
the CPU headroom is worth more than 1 °C. `CONFIG_ESP_WIFI_SLP_IRAM_OPT` is kept,
because it costs nothing. The active-window result is the interesting one —
shortening it does nothing measurable, because the receiver is on for the beacon
and its buffered burst, not for the rest of the window. `CONFIG_FREERTOS_HZ` is
already 100 and coexistence is not built in (no Bluetooth), so neither has
anything to give.

What is left is the load, and it is mostly not the CPU. The split below is an
estimate from the 76.7 → 59 °C drop rather than a meter reading, so treat it as
order of magnitude:

| Load | Current | Note |
| --- | --- | --- |
| LAN8720 PHY, 100 Mbit link | ~40 mA | fixed while the cable is in; the driver has no power-save |
| ESP32 Wi-Fi, modem sleep, DTIM 2 / listen 3 | ~30–50 mA | wakes ~3×/s for the beacon and its buffered burst |
| ESP32 CPU at 80 MHz, idle | ~10 mA | |
| AMS1117, 5 V → 3.3 V | ~0.15 W of heat | only if the board is fed 5 V |

That is a few tenths of a watt, which on a small board in still air is a 30–40 °C
rise. The three things that actually move it are all outside the firmware:

1. **Feed the 3V3 pin from a regulated 3.3 V supply.** Removes the regulator's
   0.12 W. Expect 10–15 °C.
2. **Heatsink or airflow.** Lowers the °C/W directly; 10–20 °C is typical for a
   small stick-on heatsink on the module shield.
3. **A bigger `listen_interval`.** 3 → 10 wakes a third as often, worth a couple
   of degrees, at the cost of ~1 s of unicast latency.

Two things do not work. Automatic light sleep is not usable while bridging: the
EMAC takes no `ESP_PM_NO_LIGHT_SLEEP` lock and its register state does not
survive light sleep, so frames arriving during a sleep would be lost. And
cutting Wi-Fi TX power only helps while a print job is actually transmitting,
which is the one time you want the link to be solid.

Finally, `temprature_sens_read()` is uncalibrated. Power-cycle the board, leave
it off for a few minutes, then read `/diag` within the first two seconds: that
number is roughly ambient plus a small offset, and the offset is the sensor
error. If it reads 45 °C in a 22 °C room, every reading above is 20 °C too high.

## 7. Firmware update

Two 1.5 MB app slots (`partitions.csv`). An update writes the inactive slot,
verifies the image, sets the boot partition and reboots after 1.5 s.

There is **no automatic rollback** (`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE` is
off). A bad image that still boots will keep running; one that does not boot
needs the setup AP or the USB serial path. Keep the last known-good `.bin`.

## 8. Reading `/diag`

| Field | Meaning |
| --- | --- |
| `version`, `sha` | build identity; `sha` changes even when the version does not |
| `uptime`, `temp_c`, `free_heap` | board health |
| `wifi`, `ssid`, `rssi`, `channel` | uplink state |
| `mgmt_ip`, `host` | the board's own address and configured host octet |
| `lwip_ip`, `lwip_mask`, `lwip_gw` | what lwIP actually has on the management netif; `lwip_ip` differing from `mgmt_ip` means the last change has not been applied |
| `printer_ip`, `printer_known` | address learned from the printer's traffic |
| `link` | printer's Ethernet link is up |
| `nic`, `nic_found` | printer's NIC MAC, once it has spoken |
| `wifi_rx` / `wifi_bridged` / `wifi_bridge_fail` | frames from the router, forwarded, dropped |
| `wifi_mgmt` / `wifi_arp` / `wifi_rx_err` | frames handed to lwIP, of which ARP, and how many lwIP refused (a nonzero `wifi_rx_err` with a healthy bridge means the netif is short of buffers) |
| `eth_rx` / `eth_fwd` / `eth_fwd_fail` | frames from the printer, forwarded, dropped |

Healthy after a minute: `link:1`, `nic_found:1`, `eth_rx` equal to `eth_fwd`,
`wifi_bridge_fail` and `eth_fwd_fail` at 0 (a few early failures are frames sent
before the link came up).

## 9. Limits

- one bridged device per port, IPv4/ARP only;
- the printer must send at least one frame after a reboot to be re-learned;
- the network part of the board's address follows the printer, not the router;
- ~30 s before the setup AP appears, 1–2 s bridging pause when it goes away;
- no OTA rollback.

## 10. Throughput and latency

Measured from a Wi-Fi client (laptop → AP → board → printer), 1472-byte UDP
datagrams sent to the printer's mDNS port, so nothing is printed and the printer
does not answer each frame:

| offered | received | bridged | bridge drops |
| --- | --- | --- | --- |
| 500 frames/s (6.1 Mbit/s) | 100% | 100% | 0 |
| 600 (7.3) | 98.9% | 98.9% | 0 |
| 750 (9.1) | 93.7% | 93.7% | 0 |
| 800 (9.7) | 67% | 67% | 0 |
| 1200 (14.5) | 56% | 56% | 0 |
| 1600 (19.4) | 41% | 41% | 0 |

`wifi_bridge_fail` stayed at 0 for every row, and `wifi_bridged` always equals
what arrived: the bridge forwards everything it receives. Everything above about
8 Mbit/s is lost **on the air**, before the board, so the practical figure is
**7–8 Mbit/s, roughly 1 MB/s**.

That is through the air twice — the client is on Wi-Fi too, so each frame crosses
the channel once to the AP and once to the board. A wired client would see more;
the bridge's own ceiling was never reached in these tests.

The other direction behaves the same: 1000 × 1500-byte frames from the printer in
10 s gave `eth_rx` = `eth_fwd` = 987 with no failures. The printer's own reply
rate (ICMP, ~134/s ≈ 1.6 Mbit/s) is well below what the bridge can carry, so it,
not the bridge, sets that number.

Latency is what modem sleep costs: an idle round trip is 30–230 ms (mean 136),
because the station only listens at its DTIM. While data is flowing it stays
awake and the round trip falls to 4–9 ms, so a print job starts after a few
hundred milliseconds and then streams at about 1 MB/s.

One trap when testing this yourself: send to a *closed* port and the printer
answers every frame with ICMP unreachable. At 500–900 frames/s that floods the
return path, `eth_fwd_fail` climbs, and it looks like the bridge is dropping
frames. It is the test.
