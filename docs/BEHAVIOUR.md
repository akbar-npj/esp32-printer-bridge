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
| ARP to the printer | reliable | reliable (5/5 probes) |

The latency is the DTIM wait: unicast is buffered by the AP and delivered on
the station's next wake. Bulk transfer is unaffected because the station stays
awake while data is flowing.

Modem sleep needs an AP that holds group-addressed traffic until the DTIM. Two
settings matter:

- `CONFIG_ESP_WIFI_SLP_DEFAULT_WAIT_BROADCAST_DATA_TIME=30` — the wcn36xx AP
  delivers its buffered burst over tens of milliseconds. At the default 15 ms
  the printer became **completely** unreachable in testing (the board missed
  every ARP request); at 30 ms it is reliable.
- The AP-side group-key fix (`msm8916-openwrt`,
  `wcn36xx-keep-ap-group-key-in-software.patch`) is required; without it the
  AP cannot encrypt group frames at all.

Residual limit: broadcast *bursts* are still occasionally dropped — in a
synthetic probe, 3–20 back-to-back broadcast frames were delivered roughly
three times out of four, while single frames were delivered 5/5. ARP and DHCP
are single frames and work; an mDNS announcement burst (printer discovery) can
be missed. If discovery or reachability misbehaves, set
`CONFIG_EXAMPLE_WIFI_MODEM_SLEEP=n` and reflash — that is the proven-reliable
configuration.

A die in the 70s with modem sleep on means the enclosure has no airflow — or
that the board is fed 5 V through its linear regulator, which burns another
~0.3 W next to the ESP32. Feeding the 3V3 pin directly from a regulated 3.3 V
supply (1 A is ample) removes that.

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
| `printer_ip`, `printer_known` | address learned from the printer's traffic |
| `link` | printer's Ethernet link is up |
| `nic`, `nic_found` | printer's NIC MAC, once it has spoken |
| `wifi_rx` / `wifi_bridged` / `wifi_bridge_fail` | frames from the router, forwarded, dropped |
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
