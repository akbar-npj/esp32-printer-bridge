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

While bridging, the board also answers on its own address, **192.168.9.50** by
default (`CONFIG_EXAMPLE_MANAGEMENT_ADDR` / `_NETMASK`). It is configured
statically on purpose: the board and the printer share the station MAC, so a
DHCP client here would take the printer's lease.

| URL | |
| --- | --- |
| <http://192.168.9.50/> | Wi-Fi credentials page |
| <http://192.168.9.50/ota> | firmware upload |
| <http://192.168.9.50/diag> | counters, link state and the learned MACs (JSON) |

Traffic for that address is handed to lwIP and everything else is bridged;
`frame_is_for_us()` in `main/sta2eth_main.c` does the split.

## Firmware update over Wi-Fi (OTA)

The board has two OTA slots (`partitions.csv`), so an update writes the
inactive slot and the old image stays as a fallback.

**Over the LAN, no cable or power cycle needed:**

```sh
curl --data-binary @build/printer_bridge.bin http://192.168.9.50/ota
```

or open <http://192.168.9.50/ota> and pick `build/printer_bridge.bin`. The
board verifies the image, switches the boot partition and reboots; it rejoins
the router by itself.

**If the board is unreachable** (wrong credentials, or the address collides
with another device), fall back to setup mode:

1. **Unplug the printer's Ethernet cable and power-cycle the board.** With no
   link it restarts into setup mode instead of bridging nothing.
2. Join **`printer-bridge`** (password `printbridge`).
3. Open <http://192.168.4.1/ota> and upload the image.
4. The board reboots. Plug the printer back in.

Full procedure, verification and recovery: **[docs/UPDATING.md](docs/UPDATING.md)**.

## Wi-Fi setup

With no stored credentials the board brings up a temporary setup access point,
so no Ethernet-capable host is needed:

1. Join the Wi-Fi network **`printer-bridge`**, password **`printbridge`**.
2. Open <http://192.168.4.1> (or <http://wifi.settings>).
3. Enter the router's SSID and password. The board reboots and joins.

Then move the Ethernet cable to the printer.

If the stored credentials stop working, the board falls back to this setup
mode by itself after the connection fails.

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
