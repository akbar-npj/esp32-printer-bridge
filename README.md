# esp32-printer-bridge

Firmware for a **WT32-ETH01** that gives a wired network printer a Wi-Fi link,
so it can sit on the LAN of the msm8916 router
([msm8916-openwrt](https://github.com/akbar-npj/msm8916-openwrt), see its
`Docs/Printing.md`) even though that board has no Ethernet port.

```
   printer ──eth── WT32-ETH01 (Wi-Fi station) ~~~~ mifib-v12 (AP, 192.168.8.1)
                                                            │
                                                   phone / laptop
```

The printer ends up with a normal DHCP lease from the router's `dnsmasq`, on
the router's LAN subnet. Nothing has to change on the router: no second SSID,
no concurrent AP+STA, no extra subnet, no masquerade.

This is Espressif's `examples/network/sta2eth`, vendored with the WT32-ETH01
board settings. It is **not** a fork of `esp32_eth_wifi_bridge`: that project
runs the ESP32 as an access point and cannot join an existing network.

## How it works, and what it costs

`sta2eth` is a **1-1 bridge**: it pretends its station interface has the
Ethernet NIC's MAC address and rewrites MAC addresses in both directions
(`main/ethernet_iface.c`, `mac_spoof()`). That is what lets it bridge over
three-address Wi-Fi without WDS/4-address support.

Consequences you must respect:

- **Exactly one device** on the Ethernet port. No switch with several devices.
- **The device's MAC is learned from the first frame it sends**, so a static-IP
  printer works as well as a DHCP one. A DHCP DISCOVER refreshes it, which is
  how a replaced printer is picked up. If you want a predictable address, give
  the printer a *static lease* on the router keyed to the MAC the router sees
  (the ESP32's station MAC, not the printer's).
- **IPv4 and ARP only.** The rewrite handles `0x0800` and `0x0806`; IPv6 is
  not translated.
- **The Ethernet port runs promiscuous.** The printer answers an ARP request
  from another LAN host by unicasting the reply straight to that host's MAC,
  not to the ESP32, so a filtered receiver would drop it. The MAC rewrites stay
  active: the AP only ever sees the station MAC.
- **About 7–8 Mbit/s, roughly 1 MB/s**, measured end-to-end from a Wi-Fi client.
  The bridge itself dropped nothing at any rate it was offered; the ceiling is
  the air, which the frame crosses twice. A 5 MB print job therefore takes a few
  seconds. See [docs/BEHAVIOUR.md](docs/BEHAVIOUR.md#10-throughput-and-latency).

## Hardware

WT32-ETH01 (ESP32 + LAN8720). Pin map assumed by `sdkconfig.defaults`:

| Signal | GPIO |
| --- | --- |
| RMII MDC | 23 |
| RMII MDIO | 18 |
| PHY address | 1 |
| PHY power enable | 16 |
| PHY reset | none (`-1`) |
| RMII 50 MHz clock | input on GPIO 0, from the PHY |
| Status LED | 2 (so the reconfigure button is disabled) |

`components/ethernet_init` is patched to drive the PHY supply high before the
driver probes the PHY; without it the PHY reads as absent and
`esp_eth_driver_install` fails.

## Build and flash

ESP-IDF 5.5 lives at `~/esp/esp-idf`. See [docs/TOOLCHAIN.md](docs/TOOLCHAIN.md)
for how it was installed and why the Python version is pinned.

```sh
tools/build.sh                 # idf.py build
tools/flash.sh /dev/ttyUSB0    # flash + serial monitor
```

First build takes a few minutes; after that it is incremental.

## Managing the bridge on the LAN

While bridging, the board answers on its own address on the printer's subnet:
**`<network>.50`** by default (`CONFIG_EXAMPLE_MANAGEMENT_HOST`). The network
part is learned from the printer's DHCP traffic, so the address follows the
LAN when the subnet changes:

| LAN | board |
| --- | --- |
| `192.168.9.0/24` | `192.168.9.50` |
| `192.168.20.0/24` | `192.168.20.50` |

It is static in shape on purpose: the board and the printer share the station
MAC, so a DHCP client here would take the printer's lease.

| URL | |
| --- | --- |
| `http://<address>/` | dashboard: Wi-Fi, printer, temperature, uptime |
| `http://<address>/ota` | firmware upload, with a progress bar |
| `http://<address>/api/status` | status JSON (the dashboard polls this) |
| `http://<address>/diag` | counters, link state and the learned MACs (JSON) |

The web server asks for a password (HTTP Basic auth). Default login is
**`admin` / `printbridge`**; change it on the dashboard, where it is stored in
NVS. Basic auth is a lock, not a TLS tunnel: the credentials are base64 over
plain HTTP.

**NVS wins over the build.** `CONFIG_EXAMPLE_WEB_USER` and
`CONFIG_EXAMPLE_WEB_PASSWORD` only supply the fallback used while NVS has no
saved value. Once a password is changed from the dashboard, editing those
options and reflashing does **not** change it — and an OTA update does not
either, because it only rewrites the app slot. To go back to the defaults,
change it on the dashboard again, or erase NVS:

```sh
python -m esptool --chip esp32 -p /dev/ttyUSB0 erase_region 0x9000 0x6000
```

That also clears the Wi-Fi credentials and the saved host octet.

Traffic for that address is handed to lwIP and everything else is bridged;
`frame_is_for_us()` in `main/sta2eth_main.c` does the split.

For the full "what happens if…" reference — address learning, the setup AP
policy, printer power timing, `/diag` fields and the limits — see
**[docs/BEHAVIOUR.md](docs/BEHAVIOUR.md)**.

### Temperature

The WT32-ETH01 is a plain ESP32, which IDF's `temperature_sensor` driver does
not support. The dashboard reads the PHY-owned sensor through the legacy
`temprature_sens_read()` instead. That is the **die** temperature (±5 °C), not
the ambient air; it is meant for "is the board cooking?", not for calibration.

The board is a few tenths of a watt: the station wakes at each DTIM and sleeps
in between (`CONFIG_EXAMPLE_WIFI_MODEM_SLEEP`), the LAN8720 PHY adds ~40 mA, and
the CPU runs at 160 MHz with its beacon code in IRAM. The die measures 59–60 °C in
still air with modem sleep on, against 76.7 °C with the receiver always awake.
The firmware is close to its floor at that point — a die in the 70s means the
enclosure has no airflow, that modem sleep was disabled, or that the board is fed
5 V through its linear regulator. See
[docs/BEHAVIOUR.md](docs/BEHAVIOUR.md#power-and-why-the-die-reads-warm) for the
measured trade-offs (idle latency, broadcast bursts) and
[what is left to try](docs/BEHAVIOUR.md#squeezing-the-last-degrees).

### Printer power timing

The board does not depend on the printer being on first:

- **Printer on 2 minutes after the board:** the board stays in bridge mode and
  waits for the link. When the printer powers up, the link comes up, bridging
  starts and the printer gets a DHCP lease. (The old behaviour restarted into
  setup mode after 3 s and left the printer stranded; that is gone.)
- **Printer off for 5 minutes:** the Wi-Fi link is unaffected and the board
  stays on the LAN. When the printer returns, the link comes back and it gets a
  lease again. The learned Ethernet MAC is dropped on link-down, so a
  replacement printer is picked up as well.
- **Printer off at boot:** the board still joins the router and waits at its LAN
  address. It does not start the setup AP and does not leave bridge mode, so
  plugging the printer in later still works.

### When the setup AP runs

The setup AP is a fallback for a missing **uplink**, never a reaction to the
printer:

| Situation | Uplink | Setup AP |
| --- | --- | --- |
| Normal boot, router reachable | joins, `x.x.x.50` | off |
| Printer off, router reachable | joins, `x.x.x.50` | off (the board waits for the printer) |
| Router off / wrong credentials | keeps retrying | **on** about 30 s after power-on, at `192.168.4.1` |
| Router comes back while the AP is up | joins | off, the web UI moves back to the LAN |

The station keeps retrying on its own, so a router that reboots does not need a
power cycle. The 20 s grace period keeps a normal roam or a brief router reboot
from flapping the AP.


## Firmware update over Wi-Fi (OTA)

The board has two OTA slots (`partitions.csv`), so an update writes the
inactive slot and the old image stays as a fallback.

**Over the LAN, no cable or power cycle needed:**

```sh
curl -u admin:printbridge --data-binary @build/printer_bridge.bin \
     http://192.168.9.50/ota
```

or open `http://<address>/ota` and pick `build/printer_bridge.bin`. The board
verifies the image, switches the boot partition and reboots; it rejoins the
router by itself.

**If the board is unreachable** (wrong password, wrong credentials, or the
address collides with another device), fall back to setup mode:

1. **Power-cycle the board with the router off, or just wait.** Once the uplink
   has been down for about 30 s the board raises the setup AP by itself. It
   stays in bridge mode and keeps retrying the router, so the printer is still
   bridged as soon as the router returns.
2. Join **`printer-bridge`** (password `printbridge`).
3. Open <http://192.168.4.1/ota>, log in (default `admin` / `printbridge`) and
   upload the image.
4. The board reboots and rejoins the router; the AP goes away.

Full procedure, verification and recovery: **[docs/UPDATING.md](docs/UPDATING.md)**.

## Wi-Fi setup

With no stored credentials the board brings up a temporary setup access point,
so no Ethernet-capable host is needed:

1. Join the Wi-Fi network **`printer-bridge`**, password **`printbridge`**.
2. Open <http://192.168.4.1> (or <http://wifi.settings>). Log in with the web
   password (default `admin` / `printbridge`).
3. Enter the router's SSID and password. The board reboots and joins.

Then move the Ethernet cable to the printer.

If the stored credentials stop working, the board raises the same setup AP by
itself once the uplink has been down for about 30 s; fix the credentials there and it
returns to the LAN.

To serve the setup page on the Ethernet port instead (the upstream example's
behaviour, at `http://wifi.settings`), set
`CONFIG_EXAMPLE_PROVISION_WIFI_AP=n`.

## Verifying from the router

```sh
# the printer's lease, as the router sees it
cat /tmp/dhcp.leases

# raw-socket print port and the brscan scan port
nc -w3 <printer-ip> 9100 </dev/null && echo print-ok
nc -w3 <printer-ip> 54921 </dev/null && echo scan-ok
```

Then point CUPS at it: `lpadmin -p KM1590 -E -v socket://<printer-ip>:9100 -m <ppd>`.

## Layout

```
CMakeLists.txt          IDF project
sdkconfig.defaults      board + example configuration (the part we own)
main/                   sta2eth sources, from IDF 5.5 examples/network/sta2eth
components/
  ethernet_init/        vendored; + PHY power GPIO support
  dns_server/           vendored; captive-portal DNS for the setup page
docs/
  BEHAVIOUR.md          what happens if…: addressing, AP policy, timing, /diag
  UPDATING.md           build, OTA over the LAN, verification, recovery
  TOOLCHAIN.md          IDF install, Python pinning, PlatformIO removal
  UPSTREAM-EXAMPLE.md   the example's own README, for provenance
tools/
  build.sh  flash.sh
```

Upstream: `examples/network/sta2eth`, ESP-IDF 5.5.4. Changes against it, all
kept small so the sources stay diffable against a future IDF release:

- `sdkconfig.defaults` — WT32-ETH01 board settings.
- `components/ethernet_init` — PHY power GPIO (`Kconfig.projbuild` and
  `ethernet_init.c`).
- `main/idf_component.yml` — drops the two `${IDF_PATH}/examples/...` path
  dependencies, because both components are vendored.
- `main/CMakeLists.txt` — names `ethernet_init dns_server` in `PRIV_REQUIRES`,
  which the managed dependencies used to do implicitly.
